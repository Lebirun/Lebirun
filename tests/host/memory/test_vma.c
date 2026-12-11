#include <lebirun/mem_map.h>
#include <lebirun/task.h>
#include <lebirun/vfs.h>

#include "host.h"

static int references;

void vfs_open(vfs_node_t *node, uint64_t flags)
{
    assert(node && flags == 0);
    references++;
}

void vfs_close(vfs_node_t *node)
{
    assert(node && references > 0);
    references--;
}

static void test_file_mapping_alignment(void)
{
    task_file_map_list_t list;
    vfs_node_t node = {0};

    task_file_map_list_init(&list);
    assert(task_file_map_list_add(&list, &node, 0x2100, 0x1000, 0x400, 0x600, 0) == 0);
    assert(list.count == 1 && references == 1);
    assert(list.maps[0].vaddr == 0x2000 && list.maps[0].memsz == 0x2000);
    assert(list.maps[0].offset == 0x500 && list.maps[0].filesz == 0x500);
    assert((list.maps[0].map_flags & (TASK_VMA_FILE | TASK_VMA_CLEAN)) ==
           (TASK_VMA_FILE | TASK_VMA_CLEAN));
    assert(task_file_map_list_add(&list, &node, 0x2100, 0x1000, 0x400, 0, 0) == -1);
    assert(list.count == 1 && references == 1);
    task_file_map_list_release(&list);
    assert(!list.maps && !list.count && !references);
}

static void test_unmap_splits_file_region(void)
{
    task_vm_t vm = {0};
    task_t task = {.vm = &vm};
    vfs_node_t node = {0};

    assert(task_add_vm_area(&task, &node, 0x4000, 0x4000, 0x2800, 0x2000,
                           VMM_PTE_WRITE, TASK_VMA_MMAP_FILE) == 0);
    assert((node.flags & VFS_MMAP) && vm.mmap_node_bits);
    assert(task_unmap_vm_areas(&task, 0x5000, 0x1000) == 0);
    assert(vm.file_map_count == 2 && references == 2);
    assert(vm.file_maps[0].vaddr == 0x4000 && vm.file_maps[0].memsz == 0x1000);
    assert(vm.file_maps[0].filesz == 0x1000);
    assert(vm.file_maps[1].vaddr == 0x6000 && vm.file_maps[1].memsz == 0x2000);
    assert(vm.file_maps[1].offset == 0x4000 && vm.file_maps[1].filesz == 0x800);
    assert(task_unmap_vm_areas(&task, 0x4000, 0x4000) == 0);
    assert(vm.file_map_count == 0 && references == 0);
    kfree(vm.file_maps);
}

static void test_partial_protection_and_advice(void)
{
    task_vm_t vm = {0};
    task_t task = {.vm = &vm};
    int middle;
    int i;

    assert(task_add_vm_area(&task, NULL, 0x4000, 0x3000, 0, 0,
                           VMM_PTE_USER, TASK_VMA_ANONYMOUS) == 0);
    assert(task_protect_vm_areas(&task, 0x5000, 0x1000, VMM_PTE_USER | VMM_PTE_WRITE) == 0);
    assert(task_advise_vm_areas(&task, 0x5000, 0x1000, TASK_VMA_DONTFORK, 0) == 0);
    assert(vm.file_map_count == 3);
    middle = task_isolate_vm_area(&task, 0x5000, 0x1000);
    assert(middle >= 0);
    for (i = 0; i < vm.file_map_count; i++) {
        assert(vm.file_maps[i].memsz == 0x1000);
        assert(!!(vm.file_maps[i].flags & VMM_PTE_WRITE) == (i == middle));
        assert(!!(vm.file_maps[i].map_flags & TASK_VMA_DONTFORK) == (i == middle));
    }
    kfree(vm.file_maps);
}

static void test_failed_split_preserves_mapping(void)
{
    task_vm_t vm = {0};
    task_t task = {.vm = &vm};
    vfs_node_t node = {0};
    task_file_map_t *original;

    assert(task_add_vm_area(&task, &node, 0x4000, 0x3000, 0x2000, 0x1000,
                           VMM_PTE_USER, TASK_VMA_MMAP_FILE) == 0);
    original = vm.file_maps;
    host_fail_next_realloc();
    assert(task_unmap_vm_areas(&task, 0x5000, 0x1000) == -1);
    assert(vm.file_maps == original && vm.file_map_count == 1 && references == 1);
    assert(original->vaddr == 0x4000 && original->memsz == 0x3000);
    assert(original->filesz == 0x2000 && original->offset == 0x1000);
    assert(task_unmap_vm_areas(&task, 0x5000, 0x1000) == 0);
    assert(vm.file_map_count == 2 && references == 2);
    assert(task_unmap_vm_areas(&task, 0x4000, 0x3000) == 0 && references == 0);
    kfree(vm.file_maps);
}

static void test_edge_unmaps_preserve_file_offsets(void)
{
    task_vm_t vm = {0};
    task_t task = {.vm = &vm};
    vfs_node_t node = {0};
    task_file_map_t *mapping;

    assert(task_add_vm_area(&task, &node, 0x4000, 0x4000, 0x2800, 0x8000,
                           VMM_PTE_USER, TASK_VMA_MMAP_FILE) == 0);
    assert(task_unmap_vm_areas(&task, 0x3000, 0x2000) == 0);
    assert(vm.file_map_count == 1 && references == 1);
    mapping = vm.file_maps;
    assert(mapping->vaddr == 0x5000 && mapping->memsz == 0x3000);
    assert(mapping->offset == 0x9000 && mapping->filesz == 0x1800);
    assert(task_unmap_vm_areas(&task, 0x6000, 0x3000) == 0);
    assert(vm.file_map_count == 1 && references == 1);
    assert(mapping->vaddr == 0x5000 && mapping->memsz == 0x1000);
    assert(mapping->offset == 0x9000 && mapping->filesz == 0x1000);
    assert(task_unmap_vm_areas(&task, 0x5000, 0x1000) == 0 && references == 0);
    kfree(vm.file_maps);
}

int main(void)
{
    RUN(test_file_mapping_alignment);
    RUN(test_unmap_splits_file_region);
    RUN(test_partial_protection_and_advice);
    RUN(test_failed_split_preserves_mapping);
    RUN(test_edge_unmaps_preserve_file_offsets);
    return 0;
}
