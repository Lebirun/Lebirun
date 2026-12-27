#include "syscall_defs.h"
#include <lebirun/timekeeping.h>

extern task_t *current_task;

#define SHM_INIT_COUNT 1
#define SHM_RDONLY 010000
#define SHM_RND 020000
#define IPC_CREAT 01000
#define IPC_EXCL 02000
#define IPC_RMID 0
#define IPC_SET 1
#define IPC_STAT 2
#define SHM_DEST 01000

typedef struct {
    int in_use;
    int removed;
    int key;
    int id;
    char *name;
    uint64_t size;
    uint64_t *pages;
    uint64_t page_count;
    int nattach;
    uint32_t mode;
    uint64_t uid;
    uint64_t gid;
    uint64_t requested_size;
    int64_t atime;
    int64_t dtime;
    int64_t ctime;
    pid_t creator;
    pid_t last_pid;
    uint32_t creator_uid;
    uint32_t creator_gid;
} shm_seg_t;

struct shm_stat {
    int key;
    uint32_t uid;
    uint32_t gid;
    uint32_t cuid;
    uint32_t cgid;
    uint32_t mode;
    int seq;
    unsigned long reserved[2];
    uint64_t size;
    int64_t atime;
    int64_t dtime;
    int64_t ctime;
    pid_t creator;
    pid_t last_pid;
    unsigned long nattach;
    unsigned long unused[2];
};

typedef struct shm_attachment {
    struct shm_attachment *next;
    task_vm_t *vm;
    int shmid;
    uint64_t address;
    uint64_t size;
} shm_attachment_t;

static shm_seg_t *shm_segs;
static int shm_capacity;
static unsigned int shm_next_id;
static shm_attachment_t *shm_attachments;
static mutex_t shm_lock;

static int shm_grow(void) {
    shm_seg_t *new_segments;
    int new_capacity;

    new_segments = krealloc_grow_array(shm_segs, shm_capacity, &new_capacity,
                                       SHM_INIT_COUNT, sizeof(*new_segments));
    if (!new_segments) return -1;
    shm_segs = new_segments;
    shm_capacity = new_capacity;
    return 0;
}

static void shm_reclaim_storage(void) {
    int i;

    for (i = 0; i < shm_capacity; i++) {
        if (shm_segs[i].in_use) return;
    }
    kfree(shm_segs);
    shm_segs = NULL;
    shm_capacity = 0;
}

static int shm_permission(shm_seg_t *segment, unsigned int want) {
    uint32_t bits;
    int i;

    if (!segment || !current_task) return 0;
    if (current_task->euid == 0) return 1;
    if (current_task->euid == segment->uid) bits = segment->mode >> 6;
    else {
        bits = segment->mode;
        if (current_task->egid == segment->gid) bits >>= 3;
        else for (i = 0; i < current_task->ngroups; i++) {
            if (current_task->groups[i] != segment->gid) continue;
            bits >>= 3;
            break;
        }
    }
    return (bits & want) == want;
}

static void shm_free_segment(shm_seg_t *segment) {
    uint64_t i;

    if (!segment || !segment->in_use || segment->nattach != 0) return;
    for (i = 0; i < segment->page_count; i++) {
        if (segment->pages[i]) pfa_free(segment->pages[i]);
    }
    if (segment->pages) kfree(segment->pages);
    kfree(segment->name);
    memset(segment, 0, sizeof(*segment));
}

static int shm_allocate_pages(shm_seg_t *segment, uint64_t size) {
    uint64_t i;

    segment->page_count = size / PAGE_SIZE;
    segment->pages = (uint64_t *)kmalloc(
        segment->page_count * sizeof(uint64_t));
    if (!segment->pages) return -1;
    memset(segment->pages, 0, segment->page_count * sizeof(uint64_t));
    for (i = 0; i < segment->page_count; i++) {
        segment->pages[i] = pfa_alloc();
        if (!segment->pages[i]) {
            while (i > 0) {
                i--;
                pfa_free(segment->pages[i]);
            }
            kfree(segment->pages);
            segment->pages = NULL;
            segment->page_count = 0;
            return -1;
        }
        pmm_zero_page_phys(segment->pages[i]);
    }
    return 0;
}

static int shm_range_free(uint64_t address, uint64_t size) {
    uint64_t offset;
    uint64_t end;
    uint64_t area_end;
    int i;

    if (!current_task || address + size < address)
        return 0;
    if (!((address >= USER_DYNAMIC_BASE &&
           address + size <= USER_DYNAMIC_LIMIT) ||
          (address >= USER_HIGH_DYNAMIC_BASE &&
           address + size <= USER_HIGH_DYNAMIC_LIMIT))) return 0;
    end = address + size;
    if (address < current_task->vm->user_brk &&
        end > current_task->vm->user_brk_start) return 0;
    for (i = 0; i < current_task->vm->file_map_count; i++) {
        area_end = current_task->vm->file_maps[i].vaddr +
                   current_task->vm->file_maps[i].memsz;
        if (area_end < current_task->vm->file_maps[i].vaddr) return 0;
        if (address < area_end && end > current_task->vm->file_maps[i].vaddr)
            return 0;
    }
    for (offset = 0; offset < size; offset += PAGE_SIZE) {
        if (vmm_get_phys_in_pml4(current_task->pml4_phys,
                                 address + offset) != 0) return 0;
    }
    return 1;
}

static uint64_t shm_find_address(uint64_t requested, uint64_t size) {
    uint64_t address;

    if (requested != 0) {
        address = requested & ~(PAGE_SIZE - 1);
        return shm_range_free(address, size) ? address : 0;
    }
    address = current_task->vm->mmap_next_addr;
    if (address >= USER_HIGH_DYNAMIC_BASE &&
        address <= USER_HIGH_DYNAMIC_LIMIT) {
        address &= ~(PAGE_SIZE - 1);
        while (address >= USER_HIGH_DYNAMIC_BASE + size) {
            address -= size;
            if (shm_range_free(address, size)) return address;
            address += size - PAGE_SIZE;
        }
        return 0;
    }
    if (address <= USER_DYNAMIC_BASE || address > USER_DYNAMIC_LIMIT)
        address = USER_DYNAMIC_LIMIT;
    address &= ~(PAGE_SIZE - 1);
    while (address >= USER_DYNAMIC_BASE + size) {
        address -= size;
        if (shm_range_free(address, size)) return address;
        address += size - PAGE_SIZE;
    }
    address = USER_HIGH_DYNAMIC_LIMIT & ~(PAGE_SIZE - 1);
    while (address >= USER_HIGH_DYNAMIC_BASE + size) {
        address -= size;
        if (shm_range_free(address, size)) return address;
        address += size - PAGE_SIZE;
    }
    return 0;
}

static int shm_map_segment(shm_seg_t *segment, uint64_t address,
                           int readonly) {
    uint64_t flags;
    uint64_t i;

    flags = VMM_PTE_PRESENT | VMM_PTE_USER | VMM_PTE_NX |
            VMM_PTE_NOFREE | VMM_PTE_SHARED;
    if (!readonly) flags |= VMM_PTE_WRITE;
    for (i = 0; i < segment->page_count; i++) {
        if (vmm_map_page_in_pml4(current_task->pml4_phys,
                                 address + i * PAGE_SIZE,
                                 segment->pages[i], flags) != 0) {
            while (i > 0) {
                i--;
                vmm_unmap_page_in_pml4(current_task->pml4_phys,
                                       address + i * PAGE_SIZE);
            }
            vmm_prune_user_range(current_task->pml4_phys, address,
                                 segment->size);
            return -1;
        }
    }
    return 0;
}

static task_file_map_t *shm_attachment_area(task_vm_t *vm,
                                            shm_attachment_t *a) {
    task_file_map_t *area;
    int i;

    for (i = 0; i < vm->file_map_count; i++) {
        area = &vm->file_maps[i];
        if ((area->map_flags & TASK_VMA_SHM) && area->vaddr >= a->address &&
            area->vaddr - a->address < a->size &&
            area->offset == (uint64_t)a->shmid + (area->vaddr - a->address))
            return area;
    }
    return NULL;
}

static void shm_unmap_attachment(shm_attachment_t *attachment) {
    task_file_map_t *area;
    uint64_t base;
    uint64_t size;
    uint64_t offset;

    if (!attachment || !current_task) return;
    while ((area = shm_attachment_area(current_task->vm, attachment))) {
        base = area->vaddr;
        size = area->memsz;
        for (offset = 0; offset < size; offset += PAGE_SIZE)
            vmm_unmap_page_in_pml4(current_task->pml4_phys, base + offset);
        vmm_user_tlb_sync(current_task->pml4_phys);
        vmm_prune_user_range(current_task->pml4_phys, base, size);
        if (task_unmap_vm_areas(current_task, base, size) != 0) break;
    }
}

static void shm_drop_attachment(shm_attachment_t **link) {
    shm_attachment_t *attachment;
    shm_seg_t *segment;

    attachment = *link;
    *link = attachment->next;
    segment = &shm_segs[attachment->shmid];
    if (segment->nattach > 0) segment->nattach--;
    segment->dtime = (int64_t)(timekeeping_realtime_ns() / 1000000000ULL);
    if (current_task && current_task->vm == attachment->vm)
        segment->last_pid = current_task->thread ? current_task->ppid : current_task->pid;
    if (segment->removed && segment->nattach == 0) shm_free_segment(segment);
    kfree(attachment);
}

static int shm_get(int key, uint64_t requested_size, int shmflg, char **name) {
    uint64_t size;
    int slot;
    int i;
    shm_seg_t *segment;

    mutex_lock(&shm_lock);
    if (key != 0 || name) {
        for (i = 0; i < shm_capacity; i++) {
            segment = &shm_segs[i];
            if (!segment->in_use || segment->removed ||
                (name ? (!segment->name || strcmp(segment->name, *name)) :
                 (segment->name || segment->key != key))) continue;
            if ((shmflg & IPC_CREAT) && (shmflg & IPC_EXCL)) {
                mutex_unlock(&shm_lock);
                return -EEXIST;
            }
            if (!shm_permission(&shm_segs[i],
                                (shmflg | (shmflg >> 3) | (shmflg >> 6)) & 7)) {
                mutex_unlock(&shm_lock);
                return -EACCES;
            }
            if (requested_size > shm_segs[i].requested_size) {
                mutex_unlock(&shm_lock);
                return -EINVAL;
            }
            i = segment->id;
            mutex_unlock(&shm_lock);
            return i;
        }
    }
    if (!(shmflg & IPC_CREAT) && (key != 0 || name)) {
        mutex_unlock(&shm_lock);
        return -ENOENT;
    }
    if (!requested_size || requested_size > UINT64_MAX - (PAGE_SIZE - 1)) {
        mutex_unlock(&shm_lock);
        return -EINVAL;
    }
    if (shm_next_id > INT32_MAX) {
        mutex_unlock(&shm_lock);
        return -ENOSPC;
    }
    size = (requested_size + PAGE_SIZE - 1) & ~(PAGE_SIZE - 1);
    slot = -1;
    for (i = 0; i < shm_capacity; i++) {
        if (!shm_segs[i].in_use) {
            slot = i;
            break;
        }
    }
    if (slot < 0) {
        slot = shm_capacity;
        if (shm_grow() != 0) {
            mutex_unlock(&shm_lock);
            return -ENOMEM;
        }
    }
    segment = &shm_segs[slot];
    memset(segment, 0, sizeof(*segment));
    if (shm_allocate_pages(segment, size) != 0) {
        shm_reclaim_storage();
        mutex_unlock(&shm_lock);
        return -ENOMEM;
    }
    segment->in_use = 1;
    segment->id = (int)shm_next_id++;
    if (name) {
        segment->name = *name;
        *name = NULL;
    }
    segment->key = key;
    segment->size = size;
    segment->requested_size = requested_size;
    segment->mode = (uint32_t)shmflg & 0777u;
    segment->uid = current_task ? current_task->euid : 0;
    segment->gid = current_task ? current_task->egid : 0;
    segment->creator_uid = segment->uid;
    segment->creator_gid = segment->gid;
    segment->creator = current_task ? (current_task->thread ? current_task->ppid : current_task->pid) : 0;
    segment->ctime = (int64_t)(timekeeping_realtime_ns() / 1000000000ULL);
    i = segment->id;
    mutex_unlock(&shm_lock);
    return i;
}

static int sys_shmget(int key, const char *size_ptr, int shmflg) {
    return shm_get(key, (uint64_t)(uintptr_t)size_ptr, shmflg, NULL);
}

static shm_seg_t *shm_find_id(int id) {
    int i;

    if (id < 0) return NULL;
    for (i = 0; i < shm_capacity; i++) {
        if (shm_segs[i].in_use && shm_segs[i].id == id) return &shm_segs[i];
    }
    return NULL;
}

static int64_t shmat_locked(int shmid, const char *shmaddr_ptr, int shmflg) {
    uint64_t requested;
    uint64_t address;
    uint64_t flags;
    int readonly;
    shm_seg_t *segment;
    shm_attachment_t *attachment;
    uint64_t offset;

    if (!current_task) return -ESRCH;
    if (shmflg & ~(SHM_RDONLY | SHM_RND)) return -EINVAL;
    requested = (uint64_t)(uintptr_t)shmaddr_ptr;
    if (requested != 0 && !(shmflg & SHM_RND) &&
        (requested & (PAGE_SIZE - 1)) != 0) return -EINVAL;
    attachment = (shm_attachment_t *)kmalloc(sizeof(*attachment));
    if (!attachment) return -ENOMEM;
    mutex_lock(&shm_lock);
    segment = shm_find_id(shmid);
    if (!segment || segment->removed) {
        mutex_unlock(&shm_lock);
        kfree(attachment);
        return -EINVAL;
    }
    readonly = (shmflg & SHM_RDONLY) != 0;
    if (!shm_permission(segment, readonly ? 4 : 6)) {
        mutex_unlock(&shm_lock);
        kfree(attachment);
        return -EACCES;
    }
    address = shm_find_address(requested, segment->size);
    if (!address || shm_map_segment(segment, address, readonly) != 0) {
        mutex_unlock(&shm_lock);
        kfree(attachment);
        return !address && requested ? -EINVAL : -ENOMEM;
    }
    flags = VMM_PTE_PRESENT | VMM_PTE_USER | VMM_PTE_NX |
            VMM_PTE_NOFREE | VMM_PTE_SHARED;
    if (!readonly) flags |= VMM_PTE_WRITE;
    if (task_add_vm_area(current_task, NULL, address, segment->size, 0,
                         (uint64_t)(segment - shm_segs), flags,
                         TASK_VMA_SHARED | TASK_VMA_ANONYMOUS | TASK_VMA_SHM |
                         (readonly ? 0 : TASK_VMA_MAYWRITE)) != 0) {
        for (offset = 0; offset < segment->size; offset += PAGE_SIZE) {
            vmm_unmap_page_in_pml4(current_task->pml4_phys,
                                   address + offset);
        }
        vmm_prune_user_range(current_task->pml4_phys, address, segment->size);
        mutex_unlock(&shm_lock);
        kfree(attachment);
        return -ENOMEM;
    }
    attachment->vm = current_task->vm;
    attachment->shmid = (int)(segment - shm_segs);
    attachment->address = address;
    attachment->size = segment->size;
    attachment->next = shm_attachments;
    shm_attachments = attachment;
    segment->nattach++;
    segment->atime = (int64_t)(timekeeping_realtime_ns() / 1000000000ULL);
    segment->last_pid = current_task->thread ? current_task->ppid : current_task->pid;
    current_task->vm->mmap_next_addr = address;
    mutex_unlock(&shm_lock);
    return (int64_t)address;
}

static int shmdt_locked(uint64_t shmaddr) {
    shm_attachment_t **link;

    if (!current_task) return -ESRCH;
    mutex_lock(&shm_lock);
    link = &shm_attachments;
    while (*link && ((*link)->vm != current_task->vm ||
                     (*link)->address != shmaddr)) {
        link = &(*link)->next;
    }
    if (!*link) {
        mutex_unlock(&shm_lock);
        return -EINVAL;
    }
    shm_unmap_attachment(*link);
    shm_drop_attachment(link);
    shm_reclaim_storage();
    mutex_unlock(&shm_lock);
    return 0;
}

static int64_t sys_shmat(int shmid, const char *shmaddr_ptr, int shmflg) {
    int64_t result;

    if (!current_task) return -ESRCH;
    task_vm_lock(current_task);
    result = shmat_locked(shmid, shmaddr_ptr, shmflg);
    task_vm_unlock(current_task);
    return result;
}

static int sys_shmdt(uint64_t shmaddr, const char *unused1, int unused2) {
    int result;

    (void)unused1;
    (void)unused2;
    if (!current_task) return -ESRCH;
    task_vm_lock(current_task);
    result = shmdt_locked(shmaddr);
    task_vm_unlock(current_task);
    return result;
}

void shm_prune_task(task_t *task) {
    shm_attachment_t **link;

    if (!task) return;
    mutex_lock(&shm_lock);
    link = &shm_attachments;
    while (*link) {
        if ((*link)->vm == task->vm &&
            !shm_attachment_area(task->vm, *link))
            shm_drop_attachment(link);
        else
            link = &(*link)->next;
    }
    shm_reclaim_storage();
    mutex_unlock(&shm_lock);
}

static int sys_shmctl(int shmid, const char *cmd_ptr, uint64_t buf) {
    int cmd;
    shm_seg_t *segment;
    struct shm_stat value;

    cmd = (int)(uintptr_t)cmd_ptr & ~0x100;
    if (cmd == IPC_SET &&
        copy_from_user(&value, (void *)(uintptr_t)buf, sizeof(value)) < 0)
        return -EFAULT;
    mutex_lock(&shm_lock);
    segment = shm_find_id(shmid);
    if (!segment) {
        mutex_unlock(&shm_lock);
        return -EINVAL;
    }
    if (cmd == IPC_STAT) {
        if (!shm_permission(segment, 4)) {
            mutex_unlock(&shm_lock);
            return -EACCES;
        }
        memset(&value, 0, sizeof(value));
        value.key = segment->removed ? 0 : segment->key;
        value.uid = segment->uid;
        value.gid = segment->gid;
        value.cuid = segment->creator_uid;
        value.cgid = segment->creator_gid;
        value.mode = segment->mode | (segment->removed ? SHM_DEST : 0);
        value.size = segment->requested_size;
        value.atime = segment->atime;
        value.dtime = segment->dtime;
        value.ctime = segment->ctime;
        value.creator = segment->creator;
        value.last_pid = segment->last_pid;
        value.nattach = segment->nattach;
        mutex_unlock(&shm_lock);
        return copy_to_user((void *)(uintptr_t)buf, &value, sizeof(value)) < 0 ? -EFAULT : 0;
    }
    if (!current_task || (current_task->euid != 0 &&
        current_task->euid != segment->uid && current_task->euid != segment->creator_uid)) {
        mutex_unlock(&shm_lock);
        return -EPERM;
    }
    if (cmd == IPC_SET) {
        segment->mode = value.mode & 0777;
        segment->uid = value.uid;
        segment->gid = value.gid;
        segment->ctime = (int64_t)(timekeeping_realtime_ns() / 1000000000ULL);
    } else if (cmd == IPC_RMID) {
        segment->removed = 1;
        segment->key = -1;
        if (segment->nattach == 0) shm_free_segment(segment);
        shm_reclaim_storage();
    } else {
        mutex_unlock(&shm_lock);
        return -EINVAL;
    }
    mutex_unlock(&shm_lock);
    return 0;
}

static int sys_shm_open(uint64_t name_ptr, const char *oflag_ptr, int mode) {
    char *name;
    int oflag;
    int flags;
    int result;

    name = copy_string_from_user_alloc((const char *)(uintptr_t)name_ptr);
    if (!name) return -EFAULT;
    if (!*name) {
        kfree(name);
        return -EINVAL;
    }
    oflag = (int)(uintptr_t)oflag_ptr;
    flags = mode & 0777;
    if (oflag & VFS_O_CREAT) flags |= IPC_CREAT;
    if (oflag & VFS_O_EXCL) flags |= IPC_EXCL;
    result = shm_get(0, PAGE_SIZE, flags, &name);
    kfree(name);
    return result;
}

static int sys_shm_unlink(uint64_t name_ptr, const char *unused1, int unused2) {
    char *name;
    shm_seg_t *segment;
    int i;
    int result;

    (void)unused1;
    (void)unused2;
    name = copy_string_from_user_alloc((const char *)(uintptr_t)name_ptr);
    if (!name) return -EFAULT;
    result = -ENOENT;
    mutex_lock(&shm_lock);
    for (i = 0; i < shm_capacity; i++) {
        segment = &shm_segs[i];
        if (!segment->in_use || segment->removed || !segment->name ||
            strcmp(segment->name, name)) continue;
        if (!current_task || (current_task->euid != 0 &&
            current_task->euid != segment->uid &&
            current_task->euid != segment->creator_uid)) {
            result = -EPERM;
            break;
        }
        segment->removed = 1;
        if (!segment->nattach) shm_free_segment(segment);
        shm_reclaim_storage();
        result = 0;
        break;
    }
    mutex_unlock(&shm_lock);
    kfree(name);
    return result;
}

uint64_t shm_mapping_count(task_vm_t *vm, uint64_t address) {
    shm_attachment_t *attachment;
    uint64_t count;

    count = 0;
    mutex_lock(&shm_lock);
    for (attachment = shm_attachments; attachment; attachment = attachment->next) {
        if (attachment->vm == vm && address >= attachment->address &&
            address - attachment->address < attachment->size) {
            count = shm_segs[attachment->shmid].nattach;
            break;
        }
    }
    mutex_unlock(&shm_lock);
    return count;
}

void shm_close_vm(task_vm_t *vm) {
    shm_attachment_t **link;

    mutex_lock(&shm_lock);
    link = &shm_attachments;
    while (*link) {
        if ((*link)->vm == vm) shm_drop_attachment(link);
        else link = &(*link)->next;
    }
    shm_reclaim_storage();
    mutex_unlock(&shm_lock);
}

int shm_fork_vm(task_vm_t *parent_vm, task_vm_t *child_vm) {
    shm_attachment_t *attachment;
    shm_attachment_t *copy;
    shm_attachment_t *copies;
    shm_attachment_t *next;

    copies = NULL;
    mutex_lock(&shm_lock);
    attachment = shm_attachments;
    while (attachment) {
        if (attachment->vm == parent_vm && shm_attachment_area(child_vm, attachment)) {
            copy = (shm_attachment_t *)kmalloc(sizeof(*copy));
            if (!copy) {
                mutex_unlock(&shm_lock);
                while (copies) {
                    next = copies->next;
                    kfree(copies);
                    copies = next;
                }
                return -ENOMEM;
            }
            *copy = *attachment;
            copy->vm = child_vm;
            copy->next = copies;
            copies = copy;
        }
        attachment = attachment->next;
    }
    copy = copies;
    while (copy) {
        shm_segs[copy->shmid].nattach++;
        copy = copy->next;
    }
    if (copies) {
        copy = copies;
        while (copy->next) copy = copy->next;
        copy->next = shm_attachments;
        shm_attachments = copies;
    }
    mutex_unlock(&shm_lock);
    return 0;
}

void syscalls_shm_init(void) {
    shm_segs = NULL;
    shm_capacity = 0;
    shm_next_id = 0;
    shm_attachments = NULL;
    mutex_init(&shm_lock);
    syscall_table_set(SYSCALL_SHMGET, (void *)(sys_shmget));
    syscall_table_set(SYSCALL_SHMAT, (void *)(sys_shmat));
    syscall_table_set(SYSCALL_SHMDT, (void *)(sys_shmdt));
    syscall_table_set(SYSCALL_SHMCTL, (void *)(sys_shmctl));
    syscall_table_set(SYSCALL_SHM_OPEN, (void *)(sys_shm_open));
    syscall_table_set(SYSCALL_SHM_UNLINK, (void *)(sys_shm_unlink));
}
