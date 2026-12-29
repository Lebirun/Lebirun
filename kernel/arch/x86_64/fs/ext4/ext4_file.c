#include <lebirun/fs/ext4/ext4.h>
#include <lebirun/mem_map.h>
#include <lebirun/tty.h>
#include <lebirun/vfs.h>
#include <lebirun/timekeeping.h>
#include <string.h>
#include <stdint.h>

extern void ext4_mark_block_dirty(ext4_fs_t *fs, uint64_t block);
extern void ext4_mark_inode_dirty(ext4_inode_cache_t *ic);

#define EXT4_RUN_SECTORS 65536u

static int ext4_no_data_blocks(ext4_fs_t *fs, ext4_inode_t *inode) {
    return !(inode->i_flags & EXT4_INODE_FLAG_EXTENTS) && !inode->i_blocks_high &&
           inode->i_blocks_lo == ((inode->i_file_acl_lo || inode->i_file_acl_high) ?
                                  fs->sectors_per_block : 0);
}

static void ext4_touch_modified(ext4_fs_t *fs, ext4_inode_cache_t *ic) {
    int64_t now;

    now = timekeeping_realtime_ns() / 1000000000ULL;
    EXT4_INODE_SET_TIME(fs, &ic->inode, i_mtime, now);
    EXT4_INODE_SET_TIME(fs, &ic->inode, i_ctime, now);
    ext4_mark_inode_dirty(ic);
}

uint64_t ext4_file_read(ext4_fs_t *fs, uint32_t ino, uint64_t offset, uint64_t size, uint8_t *buffer) {
    ext4_inode_cache_t *ic;
    uint64_t file_size;
    uint64_t bytes_read;
    uint64_t block_num;
    uint32_t block_off;
    uint32_t to_read;
    uint64_t phys_block;
    uint64_t next_phys_block;
    uint32_t max_run_blocks;
    uint32_t run_blocks;
    uint32_t run_bytes;
    uint8_t *block;
    uint8_t *inline_data;
    uint32_t i;
    uint32_t verified;
    int result;

    if (!buffer || size == 0) {
        return 0;
    }

    ic = ext4_get_inode(fs, ino);
    if (!ic) return (uint64_t)-5;

    file_size = ext4_inode_get_size(&ic->inode);

    if (offset >= file_size) {
        ext4_release_inode(ic);
        return 0;
    }

    if (size > file_size - offset) {
        size = file_size - offset;
    }

    bytes_read = 0;

    if ((ic->inode.i_mode & 0xF000) == EXT4_S_IFLNK &&
        file_size <= sizeof(ic->inode.i_block) &&
        ext4_no_data_blocks(fs, &ic->inode)) {
        inline_data = (uint8_t *)ic->inode.i_block;
        memcpy(buffer, inline_data + offset, size);
        ext4_release_inode(ic);
        return size;
    }

    while (bytes_read < size) {
        block_num = (offset + bytes_read) / fs->block_size;
        block_off = (offset + bytes_read) % fs->block_size;
        to_read = fs->block_size - block_off;

        if (to_read > size - bytes_read) {
            to_read = size - bytes_read;
        }

        max_run_blocks = 1;
        if (block_off == 0 && to_read == fs->block_size) {
            max_run_blocks = EXT4_RUN_SECTORS / fs->sectors_per_block;
            if (max_run_blocks == 0) max_run_blocks = 1;
            if (max_run_blocks > (size - bytes_read) / fs->block_size)
                max_run_blocks = (size - bytes_read) / fs->block_size;
        }
        run_blocks = ext4_inode_get_run(fs, &ic->inode, block_num,
                                        max_run_blocks, &phys_block);
        if (!run_blocks) phys_block = 0;

        if (phys_block == 0) {
            if (run_blocks > 1) to_read = run_blocks * fs->block_size;
            memset(buffer + bytes_read, 0, to_read);
        } else {
            if (block_off == 0 && to_read == fs->block_size) {
                while (run_blocks < max_run_blocks) {
                    i = ext4_inode_get_run(fs, &ic->inode, block_num + run_blocks,
                                           max_run_blocks - run_blocks, &next_phys_block);
                    if (!i || !next_phys_block ||
                        next_phys_block != phys_block + run_blocks)
                        break;
                    run_blocks += i;
                }
                run_bytes = run_blocks * fs->block_size;
                result = ext4_read_blocks_unlocked(fs, phys_block, run_blocks,
                                                   buffer + bytes_read);
                if (result >= 0) {
                    if (ic->ino != ino) break;
                    verified = 0;
                    while (result > 0 && verified < run_blocks) {
                        i = ext4_inode_get_run(fs, &ic->inode,
                            block_num + verified, run_blocks - verified,
                            &next_phys_block);
                        if (!i || next_phys_block != phys_block + verified)
                            break;
                        verified += i;
                    }
                    if (result == 0 || verified == run_blocks)
                        bytes_read += run_bytes;
                    continue;
                }
            }
            block = ext4_get_block(fs, phys_block);
            if (!block) {
                break;
            }

            memcpy(buffer + bytes_read, block + block_off, to_read);
            ext4_release_block(fs, phys_block);
        }

        bytes_read += to_read;
    }

    ext4_release_inode(ic);
    return bytes_read ? bytes_read : (uint64_t)-5;
}

int ext4_inode_set_block(ext4_fs_t *fs, ext4_inode_cache_t *ic,
                         uint64_t logical_block, uint64_t phys_block) {
    uint64_t per;
    uint64_t span;
    uint64_t owner;
    uint64_t child;
    uint32_t *slot;
    int64_t new_block;
    int depth;

    if (ic->inode.i_flags & EXT4_INODE_FLAG_EXTENTS)
        return ext4_ext_map(fs, ic, logical_block, phys_block);
    if (phys_block > UINT32_MAX) return -1;
    if (logical_block < EXT4_NDIR_BLOCKS) {
        ic->inode.i_block[logical_block] = (uint32_t)phys_block;
        return 0;
    }
    logical_block -= EXT4_NDIR_BLOCKS;
    per = fs->block_size / 4;
    span = 1;
    for (depth = 1; depth <= 3; depth++) {
        span *= per;
        if (logical_block < span) break;
        logical_block -= span;
    }
    if (depth > 3) return -1;
    owner = 0;
    slot = (uint32_t *)(void *)ic->inode.i_block + EXT4_IND_BLOCK + depth - 1;
    for (; depth > 0; depth--) {
        if (*slot == 0) {
            new_block = ext4_alloc_block(fs, phys_block);
            if (new_block < 0 || (uint64_t)new_block > UINT32_MAX ||
                ext4_zero_block(fs, (uint64_t)new_block) != 0) {
                if (new_block >= 0) ext4_free_block(fs, (uint64_t)new_block);
                if (owner) ext4_release_block(fs, owner);
                return -1;
            }
            *slot = (uint32_t)new_block;
            ext4_inode_add_blocks(fs, &ic->inode, 1);
            if (owner) ext4_mark_block_dirty(fs, owner);
        }
        child = *slot;
        if (owner) ext4_release_block(fs, owner);
        slot = (uint32_t *)ext4_get_block(fs, child);
        if (!slot) return -1;
        owner = child;
        span /= per;
        slot += logical_block / span;
        logical_block %= span;
    }
    *slot = (uint32_t)phys_block;
    ext4_mark_block_dirty(fs, owner);
    ext4_release_block(fs, owner);
    return 0;
}

uint64_t ext4_file_write_workspace(ext4_fs_t *fs, uint32_t ino,
                                   uint64_t offset, uint64_t size,
                                   const uint8_t *buffer, uint8_t *scratch,
                                   uint64_t scratch_capacity) {
    ext4_inode_cache_t *ic;
    uint64_t file_size;
    uint64_t new_size;
    int64_t new_block;
    uint64_t bytes_written;
    uint64_t block_num;
    uint32_t block_off;
    uint32_t to_write;
    uint64_t phys_block;
    uint8_t *block;
    uint8_t *inline_data;
    uint32_t max_run_blocks;
    uint32_t run_blocks;
    uint32_t run_bytes;
    uint32_t next_run;
    uint64_t next_phys_block;
    uint32_t allocated_blocks;
    uint32_t set_index;
    uint64_t allocated_first;

    if (!buffer || size == 0) {
        return 0;
    }

    if (fs->truncate_pending && fs->truncate_pending->ino == ino &&
        ext4_retry_truncate(fs) != 0)
        return (uint64_t)-5;

    ic = ext4_get_inode(fs, ino);
    if (!ic) {
        return 0;
    }

    if ((ic->inode.i_mode & 0xF000) != EXT4_S_IFREG &&
        (ic->inode.i_mode & 0xF000) != EXT4_S_IFLNK) {
        ext4_release_inode(ic);
        return 0;
    }

    file_size = ext4_inode_get_size(&ic->inode);
    new_size = offset + size;
    if (new_size < offset) {
        ext4_release_inode(ic);
        return 0;
    }

    if ((ic->inode.i_mode & 0xF000) == EXT4_S_IFLNK &&
        new_size <= sizeof(ic->inode.i_block) &&
        file_size <= sizeof(ic->inode.i_block) &&
        ext4_no_data_blocks(fs, &ic->inode)) {
        inline_data = (uint8_t *)ic->inode.i_block;
        memset(inline_data, 0, sizeof(ic->inode.i_block));
        memcpy(inline_data + offset, buffer, size);
        if (new_size > file_size) {
            ext4_inode_set_size(&ic->inode, new_size);
        }
        ext4_mark_inode_dirty(ic);
        ext4_release_inode(ic);
        return size;
    }

    bytes_written = 0;

    while (bytes_written < size) {
        block_num = (offset + bytes_written) / fs->block_size;
        block_off = (offset + bytes_written) % fs->block_size;
        to_write = fs->block_size - block_off;

        if (to_write > size - bytes_written) {
            to_write = size - bytes_written;
        }

        max_run_blocks = 1;
        if (block_off == 0 && to_write == fs->block_size) {
            max_run_blocks = EXT4_RUN_SECTORS / fs->sectors_per_block;
            if (max_run_blocks == 0) max_run_blocks = 1;
            if (max_run_blocks > (size - bytes_written) / fs->block_size)
                max_run_blocks = (size - bytes_written) / fs->block_size;
        }
        run_blocks = ext4_inode_get_run(fs, &ic->inode, block_num,
                                       max_run_blocks, &phys_block);
        if (!run_blocks) phys_block = 0;

        if (phys_block == 0 && block_off == 0 &&
            to_write == fs->block_size) {
            set_index = max_run_blocks;
            if (!(ic->inode.i_flags & EXT4_INODE_FLAG_EXTENTS)) {
                for (set_index = 1; set_index < max_run_blocks; set_index++)
                    if (ext4_inode_get_block(fs, &ic->inode, block_num + set_index)) break;
            }
            allocated_blocks = ext4_alloc_block_run(fs, 0, set_index, &allocated_first);
            if (allocated_blocks == 0) break;

            if (ext4_write_blocks(fs, allocated_first, allocated_blocks,
                                  buffer + bytes_written) != 0) {
                ext4_free_blocks(fs, allocated_first, allocated_blocks);
                break;
            }
            run_blocks = 0;
            for (set_index = 0; set_index < allocated_blocks; set_index++) {
                if (ext4_inode_set_block(fs, ic,
                        block_num + set_index,
                        allocated_first + set_index) != 0) {
                    while (set_index < allocated_blocks) {
                        ext4_free_block(fs, allocated_first + set_index);
                        set_index++;
                    }
                    break;
                }
                ext4_inode_add_blocks(fs, &ic->inode, 1);
                run_blocks++;
            }
            if (run_blocks == 0) break;
            run_bytes = run_blocks * fs->block_size;
            bytes_written += run_bytes;
            continue;
        }

        if (phys_block == 0) {
            new_block = ext4_alloc_block(fs, 0);
            if (new_block < 0) break;

            if (!block_off && fs->block_size != 4096 && scratch &&
                scratch_capacity >= fs->block_size) {
                memset(scratch, 0, fs->block_size);
                memcpy(scratch, buffer + bytes_written, to_write);
                if (ext4_write_block(fs, new_block, scratch) != 0) {
                    ext4_free_block(fs, new_block);
                    break;
                }
            } else {
                block = ext4_get_block_overwrite(fs, new_block);
                if (!block) {
                    ext4_free_block(fs, new_block);
                    break;
                }
                memset(block, 0, fs->block_size);
                memcpy(block + block_off, buffer + bytes_written, to_write);
                ext4_mark_block_dirty(fs, new_block);
                ext4_release_block(fs, new_block);
            }

            if (ext4_inode_set_block(fs, ic, block_num, new_block) != 0) {
                ext4_free_block(fs, new_block);
                break;
            }

            ext4_inode_add_blocks(fs, &ic->inode, 1);
            bytes_written += to_write;
            continue;
        }

        if (block_off == 0 && to_write == fs->block_size) {
            while (run_blocks < max_run_blocks) {
                next_run = ext4_inode_get_run(fs, &ic->inode,
                    block_num + run_blocks, max_run_blocks - run_blocks,
                    &next_phys_block);
                if (!next_run || next_phys_block != phys_block + run_blocks)
                    break;
                run_blocks += next_run;
            }
            run_bytes = run_blocks * fs->block_size;
            if (ext4_write_blocks_unlocked(fs, phys_block, run_blocks,
                                           buffer + bytes_written) != 0 ||
                ic->ino != ino) {
                break;
            }
            bytes_written += run_bytes;
            continue;
        }

        block = ext4_get_block(fs, phys_block);
        if (!block) {
            break;
        }

        memcpy(block + block_off, buffer + bytes_written, to_write);
        ext4_mark_block_dirty(fs, phys_block);
        ext4_release_block(fs, phys_block);

        bytes_written += to_write;
    }

    if (bytes_written) {
        if (offset + bytes_written > file_size)
            ext4_inode_set_size(&ic->inode, offset + bytes_written);
        ext4_touch_modified(fs, ic);
    } else {
        ext4_mark_inode_dirty(ic);
    }
    ext4_release_inode(ic);

    return bytes_written;
}

uint64_t ext4_file_write(ext4_fs_t *fs, uint32_t ino, uint64_t offset,
                         uint64_t size, const uint8_t *buffer) {
    return ext4_file_write_workspace(fs, ino, offset, size, buffer, NULL, 0);
}

struct ext4_truncate_slot {
    uint32_t index;
    uint32_t physical;
};

struct ext4_truncate_reclaim {
    uint32_t count;
    struct ext4_truncate_slot slots[];
};

static int ext4_reclaim_truncate_blocks(ext4_fs_t *fs) {
    struct ext4_truncate_reclaim *reclaim = fs->truncate_reclaim;

    if (!reclaim) return 0;
    if (ext4_sync_metadata(fs) != 0) return -1;
    while (reclaim->count) {
        if (ext4_free_block(fs, reclaim->slots[reclaim->count - 1].physical) != 0)
            return -1;
        reclaim->count--;
    }
    fs->truncate_reclaim = NULL;
    kfree(reclaim);
    return 0;
}

static int ext4_truncate_blocks(ext4_fs_t *fs, ext4_inode_cache_t *ic,
                                 uint32_t *entries, uint32_t count,
                                 unsigned int depth, uint64_t first,
                                 uint64_t new_size, uint64_t owner,
                                 uint64_t *retained) {
    struct ext4_truncate_reclaim *removed = NULL;
    uint32_t *children;
    uint8_t *block;
    uint32_t pointers, i, j, index, physical, tail;
    uint64_t span, logical, keep;
    int empty;

    pointers = fs->block_size / sizeof(uint32_t);
    span = 1;
    for (i = 0; i < depth; i++) span *= pointers;
    tail = new_size % fs->block_size;
    keep = new_size / fs->block_size + (tail != 0);

    for (i = 0; i < count; i++) {
        index = !owner && depth ? EXT4_NDIR_BLOCKS + depth - 1 : i;
        physical = owner ? entries[index] : ic->inode.i_block[index];
        if (!physical) continue;
        logical = first + i * span;
        empty = logical >= keep;
        if (depth) {
            children = (uint32_t *)ext4_get_block(fs, physical);
            if (!children) goto fail;
            if (ext4_truncate_blocks(fs, ic, children, pointers,
                                     depth - 1, logical, new_size, physical, retained) != 0) {
                ext4_release_block(fs, physical);
                goto fail;
            }
            empty = 1;
            for (j = 0; j < pointers; j++) {
                if (children[j]) {
                    empty = 0;
                    break;
                }
            }
            ext4_release_block(fs, physical);
        } else if (tail && logical == keep - 1) {
            block = ext4_get_block(fs, physical);
            if (!block) goto fail;
            memset(block + tail, 0, fs->block_size - tail);
            ext4_mark_block_dirty(fs, physical);
            ext4_release_block(fs, physical);
        }
        if (!empty) {
            (*retained)++;
            continue;
        }
        if (!removed) {
            removed = kmalloc(sizeof(*removed) + (size_t)count * sizeof(removed->slots[0]));
            if (!removed) goto fail;
            removed->count = 0;
        }
        removed->slots[removed->count++] = (struct ext4_truncate_slot){index, physical};
    }

    if (!removed) return 0;
    for (i = 0; i < removed->count; i++) {
        index = removed->slots[i].index;
        if (owner) entries[index] = 0;
        else ic->inode.i_block[index] = 0;
    }
    if (owner) ext4_mark_block_dirty(fs, owner);
    else ext4_mark_inode_dirty(ic);
    fs->truncate_reclaim = removed;
    return ext4_reclaim_truncate_blocks(fs);

fail:
    kfree(removed);
    return -1;
}

int ext4_retry_truncate(ext4_fs_t *fs) {
    ext4_inode_cache_t *ic = fs->truncate_pending;
    uint64_t size, first, span, retained, sectors;
    unsigned int depth;

    if (!ic) return 0;
    if (ext4_reclaim_truncate_blocks(fs) != 0) return -1;
    size = ext4_inode_get_size(&ic->inode);
    retained = 0;
    if (ext4_truncate_blocks(fs, ic, NULL, EXT4_NDIR_BLOCKS,
                             0, 0, size, 0, &retained) != 0)
        return -1;
    first = EXT4_NDIR_BLOCKS;
    span = fs->block_size / sizeof(uint32_t);
    for (depth = 1; depth <= 3; depth++) {
        if (ext4_truncate_blocks(fs, ic, NULL,
                                 1, depth, first, size, 0, &retained) != 0)
            return -1;
        first += span;
        span *= fs->block_size / sizeof(uint32_t);
    }
    if (ic->inode.i_file_acl_lo || ic->inode.i_file_acl_high) retained++;
    sectors = retained * fs->sectors_per_block;
    ic->inode.i_blocks_lo = (uint32_t)sectors;
    ic->inode.i_blocks_high = (uint16_t)(sectors >> 32);
    ext4_mark_inode_dirty(ic);
    if (ext4_sync_metadata(fs) != 0) return -1;
    fs->truncate_pending = NULL;
    ext4_release_inode(ic);
    return 0;
}

void ext4_discard_truncate(ext4_fs_t *fs) {
    kfree(fs->truncate_reclaim);
    fs->truncate_reclaim = NULL;
    ext4_release_inode(fs->truncate_pending);
    fs->truncate_pending = NULL;
}

static int ext4_resize_inode(ext4_fs_t *fs, ext4_inode_cache_t *ic,
                              uint64_t new_size, int defer_reclaim) {
    uint64_t old_size;
    unsigned int i;
    int result;

    old_size = ext4_inode_get_size(&ic->inode);
    if (ext4_retry_truncate(fs) != 0)
        return defer_reclaim && fs->truncate_pending == ic && new_size == old_size ? 0 : -1;
    if (new_size == old_size && new_size != 0) return 0;
    if (ic->inode.i_flags & EXT4_INODE_FLAG_EXTENTS) {
        result = ext4_ext_truncate(fs, ic, new_size);
        return result ? result : ext4_sync(fs);
    }
    if (!old_size && !new_size) {
        for (i = 0; i < EXT4_N_BLOCKS && !ic->inode.i_block[i]; i++);
        if (i == EXT4_N_BLOCKS) return 0;
    }

    ext4_inode_set_size(&ic->inode, new_size);
    ext4_mark_inode_dirty(ic);
    if (ext4_sync_metadata(fs) != 0) {
        ext4_inode_set_size(&ic->inode, old_size);
        ext4_mark_inode_dirty(ic);
        return -1;
    }
    if (new_size > old_size) return 0;

    ic->ref_count++;
    fs->truncate_pending = ic;
    result = ext4_retry_truncate(fs);
    return defer_reclaim ? 0 : result;
}

int ext4_file_truncate(ext4_fs_t *fs, uint32_t ino, uint64_t new_size) {
    ext4_inode_cache_t *ic;
    int result;

    ic = ext4_get_inode(fs, ino);
    if (!ic) return -1;
    result = -1;
    if ((ic->inode.i_mode & 0xF000) == EXT4_S_IFREG) {
        result = ext4_resize_inode(fs, ic, new_size, 1);
        if (result == 0) ext4_touch_modified(fs, ic);
    }
    ext4_release_inode(ic);
    return result;
}

int ext4_truncate_inode(ext4_fs_t *fs, ext4_inode_cache_t *ic, uint64_t new_size) {
    return ext4_resize_inode(fs, ic, new_size, 0);
}

int ext4_create_owned_file(ext4_fs_t *fs, uint32_t parent_ino, const char *name,
                           uint16_t mode, uint32_t uid, uint32_t gid) {
    uint32_t existing;
    int new_ino;
    uint8_t file_type;

    if (!name) {
        return -1;
    }

    if (ext4_dir_lookup(fs, parent_ino, name, &existing) == 0) {
        return -1;
    }

    new_ino = ext4_alloc_inode(fs, mode, uid, gid);
    if (new_ino < 0) {
        return -1;
    }

    file_type = ext4_mode_to_type(mode);

    if (ext4_dir_add_entry(fs, parent_ino, name, new_ino, file_type) != 0) {
        ext4_free_inode(fs, new_ino);
        return -1;
    }

    return new_ino;
}

int ext4_create_file(ext4_fs_t *fs, uint32_t parent_ino, const char *name,
                     uint16_t mode) {
    return ext4_create_owned_file(fs, parent_ino, name, mode, 0, 0);
}

static int ext4_orphan_add(ext4_fs_t *fs, ext4_inode_cache_t *ic, uint32_t ino) {
    ic->inode.i_dtime = fs->sb.s_last_orphan;
    ext4_mark_inode_dirty(ic);
    fs->sb.s_last_orphan = ino;
    fs->super_dirty = true;
    return ext4_sync(fs);
}

static void ext4_orphan_cancel(ext4_fs_t *fs, ext4_inode_cache_t *ic) {
    fs->sb.s_last_orphan = ic->inode.i_dtime;
    fs->super_dirty = true;
    ic->inode.i_dtime = 0;
    ext4_mark_inode_dirty(ic);
    ext4_sync(fs);
}

int ext4_finish_orphan(ext4_fs_t *fs, uint32_t ino) {
    ext4_inode_cache_t *ic;
    ext4_inode_cache_t *previous;
    uint32_t cursor;
    uint32_t prev;
    uint32_t next;
    uint64_t remaining;
    int inline_symlink;

    if (fs->read_only || !fs->sb.s_last_orphan ||
        ext4_vfs_inode_held(fs, ino, 0)) return 0;
    prev = 0;
    cursor = fs->sb.s_last_orphan;
    remaining = fs->total_inodes;
    while (cursor && remaining--) {
        ic = ext4_get_inode(fs, cursor);
        if (!ic) return -1;
        next = ic->inode.i_dtime;
        if (cursor != ino) {
            ext4_release_inode(ic);
            prev = cursor;
            cursor = next;
            continue;
        }
        if (ic->inode.i_links_count) {
            ext4_release_inode(ic);
            return 0;
        }
        previous = prev ? ext4_get_inode(fs, prev) : NULL;
        if (prev && !previous) {
            ext4_release_inode(ic);
            return -1;
        }
        inline_symlink = (ic->inode.i_mode & 0xF000) == EXT4_S_IFLNK &&
                         ext4_inode_get_size(&ic->inode) <= sizeof(ic->inode.i_block) &&
                         ext4_no_data_blocks(fs, &ic->inode);
        if (!inline_symlink && ext4_truncate_inode(fs, ic, 0) != 0) {
            ext4_release_inode(ic);
            if (previous) ext4_release_inode(previous);
            return -1;
        }
        ext4_release_inode(ic);
        if (previous) {
            previous->inode.i_dtime = next;
            ext4_mark_inode_dirty(previous);
        } else {
            fs->sb.s_last_orphan = next;
            fs->super_dirty = true;
        }
        if (ext4_sync(fs) != 0 || ext4_free_inode(fs, ino) != 0) {
            if (previous) {
                previous->inode.i_dtime = ino;
                ext4_mark_inode_dirty(previous);
                ext4_release_inode(previous);
            } else {
                fs->sb.s_last_orphan = ino;
                fs->super_dirty = true;
            }
            return -1;
        }
        if (previous) ext4_release_inode(previous);
        return ext4_sync(fs);
    }
    return cursor ? -1 : 0;
}

static int ext4_drop_link(ext4_fs_t *fs, ext4_inode_cache_t *ic,
                          uint32_t ino, uint32_t parent_ino) {
    ext4_inode_cache_t *parent;
    int orphan;
    int held;

    if ((ic->inode.i_mode & 0xF000) == EXT4_S_IFDIR) {
        ic->inode.i_links_count = 0;
        parent = ext4_get_inode(fs, parent_ino);
        if (parent) {
            if (parent->inode.i_links_count > 2) parent->inode.i_links_count--;
            ext4_mark_inode_dirty(parent);
            ext4_release_inode(parent);
        }
    } else {
        ic->inode.i_links_count--;
    }
    orphan = !ic->inode.i_links_count;
    held = orphan && ext4_vfs_inode_held(fs, ino, 1);
    ext4_mark_inode_dirty(ic);
    ext4_release_inode(ic);
    if (ext4_sync(fs) != 0) return -1;
    return orphan && !held ? ext4_finish_orphan(fs, ino) : 0;
}

int ext4_unlink_file(ext4_fs_t *fs, uint32_t parent_ino, const char *name) {
    uint32_t ino;
    ext4_inode_cache_t *ic;
    int orphan;
    int is_dir;

    if (!name || ext4_dir_lookup(fs, parent_ino, name, &ino)) return -2;
    ic = ext4_get_inode(fs, ino);
    if (!ic) return -5;
    is_dir = (ic->inode.i_mode & 0xF000) == EXT4_S_IFDIR;
    if (!ic->inode.i_links_count || (is_dir && !ext4_dir_is_empty(fs, ino))) {
        ext4_release_inode(ic);
        return is_dir ? -39 : -5;
    }

    orphan = is_dir || ic->inode.i_links_count == 1;
    if (orphan && ext4_orphan_add(fs, ic, ino) != 0) {
        ext4_orphan_cancel(fs, ic);
        ext4_release_inode(ic);
        return -5;
    }
    if (ext4_dir_remove_entry(fs, parent_ino, name) != 0) {
        if (orphan) ext4_orphan_cancel(fs, ic);
        ext4_release_inode(ic);
        return -5;
    }
    return ext4_drop_link(fs, ic, ino, parent_ino);
}

int ext4_link_file(ext4_fs_t *fs, uint32_t ino, uint32_t parent_ino,
                   const char *name) {
    uint32_t existing;
    ext4_inode_cache_t *ic;
    uint8_t file_type;

    if (!fs || !name) return -1;
    if (ext4_dir_lookup(fs, parent_ino, name, &existing) == 0) return -17;
    ic = ext4_get_inode(fs, ino);
    if (!ic) return -1;
    if ((ic->inode.i_mode & 0xF000) == EXT4_S_IFDIR ||
        ic->inode.i_links_count == UINT16_MAX) {
        ext4_release_inode(ic);
        return -1;
    }
    file_type = ext4_mode_to_type(ic->inode.i_mode);
    ic->inode.i_links_count++;
    ext4_mark_inode_dirty(ic);
    if (ext4_dir_add_entry(fs, parent_ino, name, ino, file_type) != 0) {
        ic->inode.i_links_count--;
        ext4_mark_inode_dirty(ic);
        ext4_release_inode(ic);
        return -1;
    }
    ext4_release_inode(ic);
    return 0;
}

struct ext4_dir_move {
    ext4_inode_cache_t *dir, *old_parent, *new_parent;
    uint8_t *block;
    uint64_t phys;
    ext4_dir_entry_t *dotdot;
};

static int ext4_prepare_dir_move(ext4_fs_t *fs, struct ext4_dir_move *move,
                                 uint32_t ino, uint32_t old_parent, uint32_t new_parent) {
    unsigned int offset;

    move->dir = ext4_get_inode(fs, ino);
    if (!move->dir) return -5;
    move->old_parent = ext4_get_inode(fs, old_parent);
    move->new_parent = ext4_get_inode(fs, new_parent);
    if (!move->old_parent || !move->new_parent) return -5;
    move->phys = ext4_inode_get_block(fs, &move->dir->inode, 0);
    if (!move->phys || !(move->block = ext4_get_block(fs, move->phys))) return -5;
    offset = ((ext4_dir_entry_t *)move->block)->rec_len;
    if (offset < 12 || offset > fs->block_size - 12) return -5;
    move->dotdot = (ext4_dir_entry_t *)(move->block + offset);
    if (move->dotdot->name_len != 2 || move->dotdot->name[0] != '.' ||
        move->dotdot->name[1] != '.' || move->dotdot->inode != old_parent)
        return -5;
    return 0;
}

static void ext4_finish_dir_move(ext4_fs_t *fs, struct ext4_dir_move *move,
                                 uint32_t ino, uint32_t new_parent, int success) {
    if (success && move->dotdot) {
        move->dotdot->inode = new_parent;
        ext4_dir_csum(fs, ino, &move->dir->inode, move->block);
        ext4_mark_block_dirty(fs, move->phys);
        if (move->old_parent->inode.i_links_count > 2)
            move->old_parent->inode.i_links_count--;
        if (move->new_parent->inode.i_links_count > 1 &&
            move->new_parent->inode.i_links_count < 65000)
            move->new_parent->inode.i_links_count++;
        ext4_mark_inode_dirty(move->old_parent);
        ext4_mark_inode_dirty(move->new_parent);
    }
    if (move->block) ext4_release_block(fs, move->phys);
    if (move->dir) ext4_release_inode(move->dir);
    if (move->old_parent) ext4_release_inode(move->old_parent);
    if (move->new_parent) ext4_release_inode(move->new_parent);
}

int ext4_rename_file(ext4_fs_t *fs, uint32_t old_parent_ino, const char *old_name,
                     uint32_t new_parent_ino, const char *new_name, unsigned int flags) {
    uint32_t ino;
    uint32_t existing_ino;
    uint32_t ancestor;
    uint32_t parent;
    uint64_t remaining;
    ext4_inode_cache_t *ic;
    ext4_inode_cache_t *target;
    uint8_t file_type;
    uint8_t target_type;
    int has_target;
    int orphan;
    int result;
    struct ext4_dir_move move = {0};

    if (!old_name || !new_name || !strcmp(old_name, ".") ||
        !strcmp(old_name, "..") || !strcmp(new_name, ".") ||
        !strcmp(new_name, "..")) return -22;
    result = ext4_dir_lookup(fs, old_parent_ino, old_name, &ino);
    if (result) return result;
    result = ext4_dir_lookup(fs, new_parent_ino, new_name, &existing_ino);
    if (result && result != -2) return result;
    has_target = result == 0;
    if (has_target && (flags & VFS_RENAME_NOREPLACE)) return -17;
    if (has_target && existing_ino == ino) return 0;

    ic = ext4_get_inode(fs, ino);
    if (!ic) return -5;
    file_type = ext4_mode_to_type(ic->inode.i_mode);
    ext4_release_inode(ic);

    if (file_type == EXT4_FT_DIR) {
        ancestor = new_parent_ino;
        remaining = fs->total_inodes;
        while (ancestor != EXT4_ROOT_INO && remaining--) {
            if (ancestor == ino) return -22;
            if (ext4_dir_lookup(fs, ancestor, "..", &parent) ||
                parent == ancestor) return -5;
            ancestor = parent;
        }
        if (ancestor != EXT4_ROOT_INO) return -5;
    }

    target = NULL;
    target_type = 0;
    orphan = 0;
    if (has_target) {
        target = ext4_get_inode(fs, existing_ino);
        if (!target) return -5;
        target_type = ext4_mode_to_type(target->inode.i_mode);
        if ((target_type == EXT4_FT_DIR) != (file_type == EXT4_FT_DIR)) {
            ext4_release_inode(target);
            return target_type == EXT4_FT_DIR ? -21 : -20;
        }
        if (target_type == EXT4_FT_DIR && !ext4_dir_is_empty(fs, existing_ino)) {
            ext4_release_inode(target);
            return -39;
        }
        orphan = target_type == EXT4_FT_DIR || target->inode.i_links_count == 1;
        if (orphan && ext4_orphan_add(fs, target, existing_ino) != 0) {
            ext4_orphan_cancel(fs, target);
            ext4_release_inode(target);
            return -5;
        }
    }
    result = 0;
    if (file_type == EXT4_FT_DIR && old_parent_ino != new_parent_ino)
        result = ext4_prepare_dir_move(fs, &move, ino, old_parent_ino, new_parent_ino);
    if (!result && target) {
        result = ext4_dir_replace_entry(fs, new_parent_ino, new_name, ino, file_type);
    } else if (!result) {
        result = ext4_dir_add_entry(fs, new_parent_ino, new_name, ino, file_type);
    }
    if (!result && ext4_dir_remove_entry(fs, old_parent_ino, old_name)) {
        if (target)
            ext4_dir_replace_entry(fs, new_parent_ino, new_name, existing_ino, target_type);
        else
            ext4_dir_remove_entry(fs, new_parent_ino, new_name);
        result = -5;
    }
    ext4_finish_dir_move(fs, &move, ino, new_parent_ino, !result);
    if (result) {
        if (orphan) ext4_orphan_cancel(fs, target);
        if (target) ext4_release_inode(target);
        return result;
    }
    if (target) ext4_drop_link(fs, target, existing_ino, new_parent_ino);
    return 0;
}
