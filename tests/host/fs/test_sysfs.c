#include <errno.h>
#include <string.h>

#include <lebirun/mem_map.h>
#include <lebirun/smp.h>
#include <lebirun/vfs.h>

#include "host.h"

void sysfs_init(void);
void sysfs_reclaim_unused(void);

static cpu_info_t topology[6];
cpu_info_t *cpus = topology;
int cpu_count = 4;
static vfs_fs_type_t *registered;
static uint64_t dirty_page = UINT64_MAX;

int __wrap_vfs_register_fs(vfs_fs_type_t *fs)
{
    assert(!registered && strcmp(fs->name, "sysfs") == 0);
    registered = fs;
    return 0;
}

uint64_t pfa_find_dirty_file_data(vfs_node_t *node, uint64_t start, uint64_t end)
{
    assert(node);
    if (dirty_page == UINT64_MAX || dirty_page + PAGE_SIZE <= start || dirty_page >= end)
        return end;
    return dirty_page > start ? dirty_page : start;
}

static int seek_through_disk_holes(vfs_node_t *node, uint64_t *offset, int whence)
{
    assert(*offset < node->length);
    return whence == VFS_SEEK_DATA ? -ENXIO : 0;
}

static void test_vfs_sparse_seek_includes_dirty_pages(void)
{
    const vfs_node_ops_t ops = {.seek_sparse = seek_through_disk_holes};
    vfs_node_t node = {.length = 4 * PAGE_SIZE, .ops = &ops};
    uint64_t offset = 0;

    dirty_page = PAGE_SIZE;
    assert(vfs_seek_sparse(&node, &offset, VFS_SEEK_DATA) == 0 && offset == PAGE_SIZE);
    offset += 7;
    assert(vfs_seek_sparse(&node, &offset, VFS_SEEK_DATA) == 0 && offset == PAGE_SIZE + 7);
    assert(vfs_seek_sparse(&node, &offset, VFS_SEEK_HOLE) == 0 && offset == 2 * PAGE_SIZE);
    assert(vfs_seek_sparse(&node, &offset, VFS_SEEK_DATA) == -ENXIO);
    dirty_page = UINT64_MAX;
}

static void test_vfs_sparse_seek_default_and_eof(void)
{
    vfs_node_t node = {.length = PAGE_SIZE + 7};
    uint64_t offset = PAGE_SIZE;

    assert(vfs_seek_sparse(&node, &offset, VFS_SEEK_DATA) == 0 && offset == PAGE_SIZE);
    assert(vfs_seek_sparse(&node, &offset, VFS_SEEK_HOLE) == 0 && offset == node.length);
    assert(vfs_seek_sparse(&node, &offset, VFS_SEEK_DATA) == -ENXIO);
    assert(vfs_seek_sparse(&node, &offset, VFS_SEEK_HOLE) == -ENXIO);
}

static void test_vfs_split_path(void)
{
    char *parent;
    char *leaf;

    assert(vfs_split_path_alloc("/dir/subdir/file", &parent, &leaf) == 0);
    assert(strcmp(parent, "/dir/subdir") == 0 && strcmp(leaf, "file") == 0);
    kfree(parent);
    kfree(leaf);
    assert(vfs_split_path_alloc("file", &parent, &leaf) == 0);
    assert(strcmp(parent, "/") == 0 && strcmp(leaf, "file") == 0);
    kfree(parent);
    kfree(leaf);
    assert(vfs_split_path_alloc("/dir/", &parent, &leaf) == -1);
    assert(!parent && !leaf);
}

static void test_vfs_long_names_can_be_replaced(void)
{
    char name[VFS_MAX_NAME + 2];
    vfs_node_t node = {0};
    dirent_t entry = {0};

    memset(name, 'a', sizeof(name) - 1);
    name[sizeof(name) - 1] = 0;
    assert(vfs_node_set_name(&node, name) == 0 && (node.flags & VFS_NAME_DYNAMIC));
    assert(vfs_dirent_set_name(&entry, name) == 0 && entry.name_dynamic);
    assert(strcmp(vfs_node_name(&node), name) == 0 && strcmp(vfs_dirent_name(&entry), name) == 0);
    assert(vfs_node_set_name(&node, "short") == 0 && !(node.flags & VFS_NAME_DYNAMIC));
    assert(vfs_dirent_set_name(&entry, "short") == 0 && !entry.name_dynamic);
    assert(strcmp(vfs_node_name(&node), "short") == 0 && strcmp(vfs_dirent_name(&entry), "short") == 0);
    vfs_node_release_name(&node);
    vfs_dirent_release_name(&entry);
}

static vfs_node_t *child(vfs_node_t *parent, const char *name)
{
    vfs_node_t *node;

    assert(parent && parent->finddir);
    node = parent->finddir(parent, name);
    assert(node && node->parent == parent && strcmp(node->name, name) == 0);
    return node;
}

static vfs_node_t *cpu_directory(vfs_node_t *root)
{
    return child(child(child(root, "devices"), "system"), "cpu");
}

static void check_read(vfs_node_t *node, uint64_t offset, const char *expected)
{
    uint8_t output[32];
    size_t size = strlen(expected);

    memset(output, '!', sizeof(output));
    assert(node->read && size < sizeof(output));
    assert(node->read(node, offset, sizeof(output), output) == size);
    assert(memcmp(output, expected, size) == 0 && output[size] == '!');
}

static void test_sysfs_root_and_nested_directories(void)
{
    const char *names[] = {"devices", "class", "block", "kernel", "fs", "bus"};
    vfs_node_t *root = registered->mount(NULL, "/sys");
    vfs_node_t *node;
    dirent_t *entry;
    size_t i;

    assert(root && VFS_GET_TYPE(root->flags) == VFS_DIRECTORY);
    for (i = 0; i < sizeof(names) / sizeof(*names); i++) {
        entry = root->readdir(root, i);
        assert(entry && entry->type == VFS_DIRECTORY && strcmp(entry->name, names[i]) == 0);
        assert(VFS_GET_TYPE(child(root, names[i])->flags) == VFS_DIRECTORY);
    }
    assert(!root->readdir(root, i) && !root->finddir(root, "absent"));
    node = child(child(root, "class"), "power_supply");
    assert(!node->readdir(node, 0) && !node->finddir(node, "absent"));
    node = child(child(child(root, "kernel"), "mm"), "hugepages");
    assert(!node->readdir(node, 0));
    assert(registered->unmount(root) == 0);
}

static void test_sysfs_cpu_masks_and_partial_reads(void)
{
    vfs_node_t *cpu = cpu_directory(registered->mount(NULL, "/sys"));
    vfs_node_t *online = child(cpu, "online");
    uint8_t chunk[3] = {0, 0, '!'};

    topology[0].active = topology[1].active = topology[3].active = 1;
    check_read(online, 0, "0-1,3\n");
    check_read(online, 2, "1,3\n");
    check_read(online, 6, "");
    assert(online->read(online, 1, 2, chunk) == 2 && memcmp(chunk, "-1!", 3) == 0);
    check_read(child(cpu, "possible"), 0, "0-3\n");
    check_read(child(cpu, "present"), 0, "0-3\n");
    check_read(child(cpu, "kernel_max"), 0, "255\n");
    topology[1].active = 0;
    check_read(online, 0, "0,3\n");
}

static void test_sysfs_cpu_nodes_survive_topology_growth(void)
{
    vfs_node_t *cpu = cpu_directory(registered->mount(NULL, "/sys"));
    vfs_node_t *first = child(cpu, "cpu3");
    vfs_node_t *online = child(first, "online");
    vfs_node_t *added;
    dirent_t *entry;

    check_read(online, 0, "1\n");
    check_read(child(child(cpu, "cpu0"), "online"), 0, "1\n");
    check_read(child(child(cpu, "cpu2"), "online"), 0, "0\n");
    assert(!cpu->finddir(cpu, "cpu5") && !cpu->finddir(cpu, "cpuX") &&
           !cpu->finddir(cpu, "cpu1x"));
    cpu_count = 6;
    added = child(cpu, "cpu5");
    assert(child(cpu, "cpu3") == first && child(first, "online") == online);
    check_read(child(added, "online"), 0, "0\n");
    topology[5].active = 1;
    check_read(child(added, "online"), 0, "1\n");
    entry = cpu->readdir(cpu, 5);
    assert(entry && entry->type == VFS_DIRECTORY && strcmp(entry->name, "cpu5") == 0);
    entry = cpu->readdir(cpu, 6);
    assert(entry && entry->type == VFS_FILE && strcmp(entry->name, "online") == 0);
    assert(!cpu->readdir(cpu, 10) && !added->readdir(added, 1));
}

static void test_sysfs_reclaim_keeps_referenced_subtree(void)
{
    vfs_node_t *root = registered->mount(NULL, "/sys");
    vfs_node_t *cpu = cpu_directory(root);
    vfs_node_t *online = child(cpu, "online");

    online->ref_count++;
    sysfs_reclaim_unused();
    assert(cpu_directory(root) == cpu && child(cpu, "online") == online);
    check_read(online, 0, "0,3,5\n");
    online->ref_count--;
    sysfs_reclaim_unused();
    check_read(child(cpu_directory(root), "possible"), 0, "0-5\n");
    sysfs_reclaim_unused();
}

int main(void)
{
    RUN(test_vfs_sparse_seek_includes_dirty_pages);
    RUN(test_vfs_sparse_seek_default_and_eof);
    RUN(test_vfs_split_path);
    RUN(test_vfs_long_names_can_be_replaced);
    sysfs_init();
    assert(registered);
    RUN(test_sysfs_root_and_nested_directories);
    RUN(test_sysfs_cpu_masks_and_partial_reads);
    RUN(test_sysfs_cpu_nodes_survive_topology_growth);
    RUN(test_sysfs_reclaim_keeps_referenced_subtree);
    return 0;
}
