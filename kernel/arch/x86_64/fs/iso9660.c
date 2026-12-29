#include <lebirun/iso9660.h>
#include <lebirun/mem_map.h>
#include <lebirun/common.h>
#include <lebirun/vfs.h>
#include <string.h>

static iso9660_context_t iso_ctx;
static int iso_initialized = 0;
static vfs_fs_type_t iso_fs_type;
static dirent_t iso_dirent;

static uint64_t iso_vfs_read(vfs_node_t *node, uint64_t offset, uint64_t size, uint8_t *buffer);
static void iso_vfs_open(vfs_node_t *node, uint64_t flags);
static void iso_vfs_close(vfs_node_t *node);
static dirent_t *iso_vfs_readdir(vfs_node_t *node, uint64_t index);
static vfs_node_t *iso_vfs_finddir(vfs_node_t *node, const char *name);

static uint16_t read_le16(const uint8_t *p) {
    return (uint16_t)p[0] | ((uint16_t)p[1] << 8);
}

static uint32_t read_le32(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static void iso_name_to_lower(const uint8_t *src, uint8_t src_len, char *dst, size_t dst_size) {
    uint8_t i;
    uint8_t out_len;
    char c;

    out_len = 0;
    for (i = 0; i < src_len && out_len < dst_size - 1; i++) {
        c = (char)src[i];
        if (c == ';')
            break;
        if (c >= 'A' && c <= 'Z')
            c = c + ('a' - 'A');
        dst[out_len++] = c;
    }
    if (out_len > 1 && dst[out_len - 1] == '.')
        out_len--;
    dst[out_len] = '\0';
}

void iso9660_init(uint64_t mod_start, uint64_t mod_end) {
    uint8_t *base;
    uint64_t mod_size;
    uint64_t offset;
    iso9660_pvd_t *pvd;
    iso9660_dirent_t *root_de;

    mod_size = mod_end - mod_start;
    base = (uint8_t *)(mod_start + KERNEL_VMA);

    if (mod_size < ISO9660_SYSTEM_AREA_SIZE + ISO9660_SECTOR_SIZE)
        return;

    pvd = NULL;
    offset = ISO9660_SYSTEM_AREA_SIZE;
    while (offset + ISO9660_SECTOR_SIZE <= mod_size) {
        uint8_t *vd = base + offset;
        if (memcmp(vd + 1, "CD001", 5) != 0)
            break;
        if (vd[0] == ISO9660_VD_PRIMARY) {
            pvd = (iso9660_pvd_t *)vd;
            break;
        }
        if (vd[0] == ISO9660_VD_TERMINATOR)
            break;
        offset += ISO9660_SECTOR_SIZE;
    }

    if (!pvd)
        return;

    iso_ctx.base = base;
    iso_ctx.size = mod_size;
    iso_ctx.pvd = pvd;
    iso_ctx.block_size = read_le16(pvd->logical_block_size);
    if (iso_ctx.block_size == 0)
        iso_ctx.block_size = ISO9660_SECTOR_SIZE;
    iso_ctx.read_fn = NULL;
    iso_ctx.read_priv = NULL;

    root_de = (iso9660_dirent_t *)pvd->root_dir_entry;
    iso_ctx.root_extent = (uint64_t)read_le32(root_de->extent_location.le) + root_de->ext_attr_length;
    iso_ctx.root_length = read_le32(root_de->data_length.le);

    iso_initialized = 1;
}

static int iso_read_data(iso9660_context_t *ctx, uint64_t byte_offset, uint64_t len, uint8_t *buf) {
    uint64_t lba;
    uint64_t off_in_sec;
    uint64_t chunk;
    uint64_t done;
    uint8_t *tmp;

    if (len > UINT64_MAX - byte_offset) return -1;
    if (ctx->base) {
        if (byte_offset + len > ctx->size)
            return -1;
        memcpy(buf, ctx->base + byte_offset, len);
        return 0;
    }
    if (!ctx->read_fn)
        return -1;

    tmp = kmalloc(ISO9660_SECTOR_SIZE);
    if (!tmp)
        return -1;

    done = 0;
    while (done < len) {
        lba = (byte_offset + done) / ISO9660_SECTOR_SIZE;
        off_in_sec = (byte_offset + done) % ISO9660_SECTOR_SIZE;
        chunk = ISO9660_SECTOR_SIZE - off_in_sec;
        if (chunk > len - done)
            chunk = len - done;
        if (ctx->read_fn(lba, 1, tmp, ctx->read_priv) < 0) {
            kfree(tmp);
            return -1;
        }
        memcpy(buf + done, tmp + off_in_sec, chunk);
        done += chunk;
    }
    kfree(tmp);
    return 0;
}

static int iso9660_init_ctx_device(iso9660_context_t *ctx, iso9660_read_fn read_fn, void *priv) {
    uint8_t *sector;
    uint64_t lba;
    iso9660_pvd_t *pvd;
    iso9660_dirent_t *root_de;

    sector = kmalloc(ISO9660_SECTOR_SIZE);
    if (!sector)
        return -1;

    pvd = NULL;
    lba = ISO9660_SYSTEM_AREA_SIZE / ISO9660_SECTOR_SIZE;

    while (1) {
        if (read_fn(lba, 1, sector, priv) < 0)
            break;
        if (memcmp(sector + 1, "CD001", 5) != 0)
            break;
        if (sector[0] == ISO9660_VD_PRIMARY) {
            pvd = (iso9660_pvd_t *)kmalloc(ISO9660_SECTOR_SIZE);
            if (pvd)
                memcpy(pvd, sector, ISO9660_SECTOR_SIZE);
            break;
        }
        if (sector[0] == ISO9660_VD_TERMINATOR)
            break;
        lba++;
    }
    kfree(sector);

    if (!pvd)
        return -1;

    ctx->base = NULL;
    ctx->size = 0;
    ctx->pvd = pvd;
    ctx->block_size = read_le16(pvd->logical_block_size);
    if (ctx->block_size == 0)
        ctx->block_size = ISO9660_SECTOR_SIZE;
    ctx->read_fn = read_fn;
    ctx->read_priv = priv;

    root_de = (iso9660_dirent_t *)pvd->root_dir_entry;
    ctx->root_extent = (uint64_t)read_le32(root_de->extent_location.le) + root_de->ext_attr_length;
    ctx->root_length = read_le32(root_de->data_length.le);

    return 0;
}

int iso9660_init_device(iso9660_read_fn read_fn, void *priv) {
    int ret;

    ret = iso9660_init_ctx_device(&iso_ctx, read_fn, priv);
    if (ret != 0)
        return ret;
    iso_initialized = 1;
    return 0;
}

static vfs_node_t *iso_create_vfs_node(iso9660_context_t *ctx, const char *name,
                                        uint64_t extent_lba,
                                        uint32_t data_length, uint8_t flags, size_t extra_count) {
    iso9660_vfs_node_t *inode;

    if (extra_count > (SIZE_MAX - sizeof(*inode)) / sizeof(*inode->extra)) return NULL;
    inode = kmalloc(sizeof(*inode) + extra_count * sizeof(*inode->extra));
    if (!inode) return NULL;
    memset(inode, 0, sizeof(iso9660_vfs_node_t));

    inode->extent_lba = extent_lba;
    inode->data_length = data_length;
    inode->ctx = ctx;
    inode->extra_count = extra_count;

    inode->vfs.mask = 0555;
    inode->vfs.uid = 0;
    inode->vfs.gid = 0;
    inode->vfs.inode = extent_lba;
    inode->vfs.length = data_length;
    inode->vfs.private_data = inode;
    inode->vfs.open = iso_vfs_open;
    inode->vfs.close = iso_vfs_close;

    if (flags & ISO9660_DE_FLAG_DIRECTORY) {
        inode->vfs.flags = VFS_DIRECTORY;
        inode->vfs.readdir = iso_vfs_readdir;
        inode->vfs.finddir = iso_vfs_finddir;
    } else {
        inode->vfs.flags = VFS_FILE;
        inode->vfs.read = iso_vfs_read;
    }

    if (vfs_node_set_name(&inode->vfs, name) != 0) {
        kfree(inode);
        return NULL;
    }

    return &inode->vfs;
}

static uint64_t iso_vfs_read(vfs_node_t *node, uint64_t offset, uint64_t size,
                              uint8_t *buffer) {
    iso9660_vfs_node_t *inode;
    uint64_t extent_size;
    uint64_t lba, unit, stride, within, chunk;
    uint64_t done;
    uint64_t amount;
    size_t i;

    if (!node || !buffer || offset >= node->length) return 0;
    inode = node->private_data;
    if (!inode || !inode->ctx) return 0;
    if (size > node->length - offset) size = node->length - offset;
    done = 0;
    for (i = 0; i <= inode->extra_count && done < size; i++) {
        lba = i ? inode->extra[i - 1].lba : inode->extent_lba;
        extent_size = i ? inode->extra[i - 1].length : inode->data_length;
        if (offset >= extent_size) {
            offset -= extent_size;
            continue;
        }
        amount = extent_size - offset;
        if (amount > size - done) amount = size - done;
        unit = (i ? inode->extra[i - 1].unit : inode->unit) * (uint64_t)inode->ctx->block_size;
        stride = unit + (i ? inode->extra[i - 1].gap : inode->gap) *
                        (uint64_t)inode->ctx->block_size;
        while (amount) {
            within = unit ? offset % unit : offset;
            chunk = unit && unit - within < amount ? unit - within : amount;
            if (iso_read_data(inode->ctx, lba * inode->ctx->block_size +
                              (unit ? offset / unit * stride : 0) + within,
                              chunk, buffer + done) < 0)
                return done ? done : (uint64_t)-5;
            offset += chunk;
            amount -= chunk;
            done += chunk;
        }
        offset = 0;
    }
    return done;
}

static void iso_vfs_open(vfs_node_t *node, uint64_t flags) {
    (void)node;
    (void)flags;
}

static void iso_vfs_close(vfs_node_t *node) {
    vfs_node_t *parent;

    if (!(node->flags & VFS_DYNAMIC) ||
        __atomic_load_n(&node->ref_count, __ATOMIC_ACQUIRE)) return;
    parent = node->parent;
    vfs_node_release_name(node);
    kfree(node->private_data);
    vfs_close(parent);
}

static iso9660_dirent_t *iso_next_record(iso9660_context_t *ctx,
                                        uint8_t *data, size_t size, size_t *offset) {
    iso9660_dirent_t *record;
    size_t left;

    while (*offset < size) {
        left = ctx->block_size - *offset % ctx->block_size;
        if (!data[*offset]) {
            if (left > size - *offset) return NULL;
            *offset += left;
            continue;
        }
        record = (iso9660_dirent_t *)(data + *offset);
        if (record->length > size - *offset || record->length > left ||
            record->length < offsetof(iso9660_dirent_t, name) ||
            record->name_length > record->length - offsetof(iso9660_dirent_t, name))
            return NULL;
        *offset += record->length;
        return record;
    }
    return NULL;
}

static int iso_scan_extents(iso9660_context_t *ctx, iso9660_dirent_t *first,
                            uint8_t *data, size_t size, size_t *offset,
                            size_t *extra, uint64_t *total) {
    iso9660_dirent_t *record;

    record = first;
    *extra = 0;
    *total = read_le32(first->data_length.le);
    while (record->file_flags & ISO9660_DE_FLAG_MULTIEXT) {
        record = iso_next_record(ctx, data, size, offset);
        if (!record || record->name_length != first->name_length ||
            memcmp(record->name, first->name, first->name_length) ||
            ((record->file_flags ^ first->file_flags) & ~ISO9660_DE_FLAG_MULTIEXT))
            return -1;
        *total += read_le32(record->data_length.le);
        (*extra)++;
    }
    return 0;
}

static uint8_t *iso_read_directory(iso9660_vfs_node_t *inode) {
    uint8_t *data;

    if (!inode || !inode->ctx || !inode->data_length) return NULL;
    data = kmalloc(inode->data_length);
    if (!data) return NULL;
    if (iso_read_data(inode->ctx, (uint64_t)inode->extent_lba * inode->ctx->block_size,
                      inode->data_length, data) == 0) return data;
    kfree(data);
    return NULL;
}

static dirent_t *iso_vfs_readdir(vfs_node_t *node, uint64_t index) {
    iso9660_vfs_node_t *inode;
    iso9660_dirent_t *record;
    uint8_t *data;
    size_t offset;
    size_t extra;
    uint64_t total;
    char name[256];

    inode = node ? node->private_data : NULL;
    data = iso_read_directory(inode);
    if (!data) return NULL;
    offset = 0;
    while ((record = iso_next_record(inode->ctx, data, inode->data_length, &offset))) {
        if (iso_scan_extents(inode->ctx, record, data, inode->data_length,
                             &offset, &extra, &total) < 0) break;
        if (record->name_length == 1 && record->name[0] <= 1) continue;
        if (index--) continue;
        iso_name_to_lower(record->name, record->name_length, name, sizeof(name));
        if (vfs_dirent_set_name(&iso_dirent, name) != 0) break;
        iso_dirent.inode = (uint64_t)read_le32(record->extent_location.le) + record->ext_attr_length;
        iso_dirent.type = (record->file_flags & ISO9660_DE_FLAG_DIRECTORY) ?
                          VFS_DIRECTORY : VFS_FILE;
        kfree(data);
        return &iso_dirent;
    }
    kfree(data);
    return NULL;
}

static vfs_node_t *iso_vfs_finddir(vfs_node_t *node, const char *name) {
    iso9660_vfs_node_t *directory;
    iso9660_vfs_node_t *inode;
    iso9660_dirent_t *record;
    uint8_t *data;
    size_t offset;
    size_t next_extent;
    size_t extra;
    size_t i;
    uint64_t total;
    char entry_name[256];
    vfs_node_t *child;

    if (!name) return NULL;
    directory = node ? node->private_data : NULL;
    data = iso_read_directory(directory);
    if (!data) return NULL;
    child = NULL;
    offset = 0;
    while ((record = iso_next_record(directory->ctx, data, directory->data_length, &offset))) {
        next_extent = offset;
        if (iso_scan_extents(directory->ctx, record, data, directory->data_length,
                             &offset, &extra, &total) < 0) break;
        if (record->name_length == 1 && record->name[0] <= 1) continue;
        iso_name_to_lower(record->name, record->name_length, entry_name, sizeof(entry_name));
        if (strcmp(entry_name, name)) continue;
        child = iso_create_vfs_node(directory->ctx, entry_name,
                                    (uint64_t)read_le32(record->extent_location.le) +
                                    record->ext_attr_length,
                                    read_le32(record->data_length.le),
                                    record->file_flags, extra);
        if (!child) break;
        inode = child->private_data;
        inode->unit = record->file_unit_size;
        inode->gap = record->interleave_gap;
        child->length = total;
        child->flags |= VFS_DYNAMIC | VFS_EMBEDDED;
        child->parent = node;
        vfs_open(node, 0);
        for (i = 0; i < extra; i++) {
            record = iso_next_record(directory->ctx, data, directory->data_length, &next_extent);
            inode->extra[i].lba = (uint64_t)read_le32(record->extent_location.le) +
                                  record->ext_attr_length;
            inode->extra[i].unit = record->file_unit_size;
            inode->extra[i].gap = record->interleave_gap;
            inode->extra[i].length = read_le32(record->data_length.le);
        }
        break;
    }
    kfree(data);
    return child;
}

static int iso_devnode_read(uint64_t lba, uint32_t count, void *buffer, void *priv) {
    vfs_node_t *dev;
    uint64_t offset;
    uint64_t size;
    uint64_t ret;

    dev = (vfs_node_t *)priv;
    if (!dev)
        return -1;
    offset = lba * ISO9660_SECTOR_SIZE;
    size = (uint64_t)count * ISO9660_SECTOR_SIZE;
    ret = vfs_read(dev, offset, size, (uint8_t *)buffer);
    if (ret != size)
        return -1;
    return 0;
}

static vfs_node_t *iso_mount(const char *device, const char *mountpoint) {
    vfs_node_t *dev_node;
    iso9660_context_t *ctx;
    vfs_node_t *root;

    (void)mountpoint;

    if (device && device[0] != '\0') {
        dev_node = vfs_namei(device);
        if (!dev_node)
            return NULL;
        ctx = (iso9660_context_t *)kmalloc(sizeof(iso9660_context_t));
        if (!ctx) {
            vfs_release(dev_node);
            return NULL;
        }
        memset(ctx, 0, sizeof(iso9660_context_t));
        if (iso9660_init_ctx_device(ctx, iso_devnode_read, dev_node) != 0) {
            kfree(ctx);
            vfs_release(dev_node);
            return NULL;
        }
        root = iso_create_vfs_node(ctx, "iso9660", ctx->root_extent,
                                    ctx->root_length,
                                    ISO9660_DE_FLAG_DIRECTORY, 0);
        if (!root) {
            kfree(ctx->pvd);
            kfree(ctx);
            vfs_release(dev_node);
            return NULL;
        }
        return root;
    }

    if (!iso_initialized)
        return NULL;

    return iso_create_vfs_node(&iso_ctx, "iso9660", iso_ctx.root_extent,
                                iso_ctx.root_length,
                                ISO9660_DE_FLAG_DIRECTORY, 0);
}

static int iso_unmount(vfs_node_t *mountpoint) {
    iso9660_vfs_node_t *inode;
    iso9660_context_t *ctx;

    if (!mountpoint)
        return -1;
    inode = (iso9660_vfs_node_t *)mountpoint->private_data;
    if (!inode)
        return -1;
    ctx = inode->ctx;
    if (ctx && ctx != &iso_ctx) {
        vfs_release(ctx->read_priv);
        if (ctx->pvd)
            kfree(ctx->pvd);
        kfree(ctx);
    }
    kfree(inode);
    return 0;
}

void KERNEL_INIT iso9660_vfs_register(void) {
    iso_fs_type.name = "iso9660";
    iso_fs_type.mount = iso_mount;
    iso_fs_type.unmount = iso_unmount;
    iso_fs_type.mount_flags = vfs_readonly_mount_flags;
    iso_fs_type.next = NULL;
    vfs_register_fs(&iso_fs_type);
}

iso9660_context_t *iso9660_get_context(void) {
    if (!iso_initialized) return NULL;
    return &iso_ctx;
}
