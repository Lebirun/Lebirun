#include <lebirun/elf.h>
#include <lebirun/mem_map.h>
#include <lebirun/tty.h>
#include <lebirun/vfs.h>
#include <lebirun/task.h>
#include <lebirun/rng.h>
#include <string.h>
#include <stdio.h>

#define ELF_STREAM_CHUNK_SIZE 512
#define ELF_USER_END 0x0000800000000000ULL

static int elf_load_node_to_pd_impl(uint64_t pd_phys, vfs_node_t *node,
                                    task_file_map_list_t *file_maps,
                                    elf_info_t *info, uint64_t **out_pages,
                                    uint64_t *out_page_count, int allow_interp,
                                    uint64_t avoid_lo, uint64_t avoid_hi);

static int elf_read_exact(vfs_node_t *node, uint64_t offset, uint64_t size,
                          void *buffer);

static int elf_check_phdrs(const Elf64_Phdr *phdr, uint16_t phnum,
                           uint64_t bias, uint64_t size) {
    uint64_t start;
    uint16_t i;

    for (i = 0; i < phnum; i++) {
        if (phdr[i].p_type == PT_DYNAMIC &&
            (phdr[i].p_offset > size ||
             phdr[i].p_filesz > size - phdr[i].p_offset)) return -11;
        if (phdr[i].p_type != PT_LOAD || phdr[i].p_memsz == 0) continue;
        if (phdr[i].p_offset > size ||
            phdr[i].p_filesz > size - phdr[i].p_offset ||
            phdr[i].p_filesz > phdr[i].p_memsz) return -11;
        start = phdr[i].p_vaddr + bias;
        if (start < bias || start < PAGE_SIZE || start >= ELF_USER_END ||
            phdr[i].p_memsz > ELF_USER_END - start) return -11;
    }
    return 0;
}

static int elf_reloc_ok(uint64_t lo, uint64_t hi, uint64_t bias,
                        uint64_t off) {
    if (off >= ELF_USER_END || hi < lo + sizeof(uint64_t)) return 0;
    return bias + off >= lo && bias + off <= hi - sizeof(uint64_t);
}

static int elf_interp_ok(char **out, uint64_t len) {
    uint64_t j;

    for (j = 0; j < len && (*out)[j]; j++);
    if (j < len && (*out)[0] == '/') return 1;
    kfree(*out);
    *out = NULL;
    return -1;
}

static int elf_interp_path_from_mem(const Elf64_Phdr *phdr, uint16_t phnum,
                                    const uint8_t *data, uint64_t size,
                                    char **out) {
    uint16_t i;
    uint64_t off;
    uint64_t len;

    *out = NULL;
    for (i = 0; i < phnum; i++) {
        if (phdr[i].p_type != PT_INTERP) continue;
        off = phdr[i].p_offset;
        len = phdr[i].p_filesz;
        if (len == 0) return 0;
        if (off > size || len > size - off) return -1;
        *out = (char *)kmalloc(len);
        if (!*out) return -1;
        memcpy(*out, data + off, len);
        return elf_interp_ok(out, len);
    }
    return 0;
}

static int elf_interp_path_from_node(vfs_node_t *node, const Elf64_Phdr *phdr,
                                     uint16_t phnum, char **out) {
    uint16_t i;
    uint64_t off;
    uint64_t len;

    *out = NULL;
    if (!node || !phdr) return -1;
    for (i = 0; i < phnum; i++) {
        if (phdr[i].p_type != PT_INTERP) continue;
        off = phdr[i].p_offset;
        len = phdr[i].p_filesz;
        if (len == 0) return 0;
        if (off > node->length || len > node->length - off) return -1;
        *out = (char *)kmalloc(len);
        if (!*out) return -1;
        if (elf_read_exact(node, off, len, (uint8_t *)*out) != 0)
            (*out)[0] = 0;
        return elf_interp_ok(out, len);
    }
    return 0;
}

static int elf_load_interp_mapped(uint64_t pd_phys, const char *path,
                                  uint64_t app_lo, uint64_t app_hi,
                                  task_file_map_list_t *file_maps,
                                  elf_info_t *interp_out,
                                  uint64_t **pages_io, uint64_t *count_io) {
    vfs_node_t *node;
    elf_info_t iinfo;
    uint64_t *ipages;
    uint64_t icount;
    uint64_t total;
    uint64_t *merged;
    int ret;

    if (!path || !interp_out || !pages_io || !count_io) return -13;
    node = vfs_namei(path);
    if (!node) return -13;
    vfs_open(node, 0);
    ipages = NULL;
    icount = 0;
    memset(&iinfo, 0, sizeof(iinfo));
    ret = elf_load_node_to_pd_impl(pd_phys, node, file_maps, &iinfo, &ipages,
                                   &icount, 0, app_lo, app_hi);
    if (ret != 0) {
        ret = (ret == -10 || ret == -12) ? -12 : -13;
        goto fail;
    }
    if (iinfo.load_base < app_hi && app_lo < iinfo.bss_end) {
        goto fail_overlap;
    }
    if (icount > 0) {
        if (icount > SIZE_MAX / sizeof(uint64_t) - *count_io) {
            goto fail_overlap;
        }
        total = *count_io + icount;
        if (*pages_io) {
            merged = (uint64_t *)krealloc(*pages_io,
                                          total * sizeof(uint64_t));
        } else {
            merged = (uint64_t *)kmalloc(total * sizeof(uint64_t));
        }
        if (!merged) {
            ret = -12;
            goto fail;
        }
        memcpy(merged + *count_io, ipages, icount * sizeof(uint64_t));
        kfree(ipages);
        *pages_io = merged;
        *count_io = total;
    }
    *interp_out = iinfo;
    vfs_close(node);
    vfs_release(node);
    return 0;

fail_overlap:
    ret = -13;
fail:
    if (ipages) kfree(ipages);
    vfs_close(node);
    vfs_release(node);
    return ret;
}

static uint64_t elf_random_pie_base(const Elf64_Phdr *phdr, uint16_t phnum,
                                    uint64_t avoid_lo, uint64_t avoid_hi) {
    uint64_t slot;
    uint64_t base;
    uint64_t lo;
    uint64_t hi;
    uint16_t i;
    int tries;

    lo = UINT64_MAX;
    hi = 0;
    for (i = 0; i < phnum; i++) {
        if (phdr[i].p_type != PT_LOAD || !phdr[i].p_memsz) continue;
        if (phdr[i].p_vaddr < lo) lo = phdr[i].p_vaddr;
        if (phdr[i].p_vaddr + phdr[i].p_memsz > hi)
            hi = phdr[i].p_vaddr + phdr[i].p_memsz;
    }
    slot = rng_get_u64() & 0x3FULL;
    base = 0x01000000ULL + slot * 0x200000ULL;
    if (lo >= hi || avoid_lo >= avoid_hi) return base;
    for (tries = 0; tries < 64; tries++) {
        base = 0x01000000ULL + ((slot + tries) & 0x3FULL) * 0x200000ULL;
        if (base + hi <= avoid_lo || avoid_hi <= base + lo) return base;
    }
    return base;
}

static int elf_vaddr_file_offset(const Elf64_Phdr *phdr, uint16_t phnum,
                                 uint64_t vaddr, uint64_t length,
                                 uint64_t *file_offset) {
    uint16_t i;
    uint64_t segment_end;

    if (!phdr || !file_offset) return -1;
    for (i = 0; i < phnum; i++) {
        if (phdr[i].p_type != PT_LOAD) continue;
        segment_end = phdr[i].p_vaddr + phdr[i].p_filesz;
        if (segment_end < phdr[i].p_vaddr) continue;
        if (vaddr < phdr[i].p_vaddr || vaddr > segment_end) continue;
        if (length > segment_end - vaddr) continue;
        *file_offset = phdr[i].p_offset + vaddr - phdr[i].p_vaddr;
        return 0;
    }
    return -1;
}

static uint64_t elf_program_header_vaddr(const Elf64_Ehdr *ehdr,
                                         const Elf64_Phdr *phdr,
                                         uint64_t pie_base) {
    uint64_t phdr_size;
    uint64_t delta;
    uint64_t vaddr;
    uint16_t i;

    if (!ehdr || !phdr) return 0;
    phdr_size = (uint64_t)ehdr->e_phnum * sizeof(Elf64_Phdr);
    for (i = 0; i < ehdr->e_phnum; i++) {
        if (phdr[i].p_type != PT_LOAD) continue;
        if (ehdr->e_phoff < phdr[i].p_offset) continue;
        delta = ehdr->e_phoff - phdr[i].p_offset;
        if (delta > phdr[i].p_filesz) continue;
        if (phdr_size > phdr[i].p_filesz - delta) continue;
        if (delta > phdr[i].p_memsz) continue;
        if (phdr_size > phdr[i].p_memsz - delta) continue;
        if (phdr[i].p_vaddr > UINT64_MAX - delta) continue;
        vaddr = phdr[i].p_vaddr + delta;
        if (vaddr > UINT64_MAX - pie_base) continue;
        return vaddr + pie_base;
    }
    return 0;
}

int elf_validate(const uint8_t *data, uint64_t size) {
    if (!data || size < sizeof(Elf64_Ehdr)) {
        return -1;
    }

    const Elf64_Ehdr *ehdr = (const Elf64_Ehdr *)data;

    if (ehdr->e_ident[0] != ELFMAG0 ||
        ehdr->e_ident[1] != ELFMAG1 ||
        ehdr->e_ident[2] != ELFMAG2 ||
        ehdr->e_ident[3] != ELFMAG3) {
        return -2;
    }

    if (ehdr->e_ident[4] != ELFCLASS64) {
        return -3;
    }

    if (ehdr->e_ident[5] != ELFDATA2LSB) {
        return -4;
    }

    if (ehdr->e_type != ET_EXEC && ehdr->e_type != ET_DYN) {
        return -5;
    }

    if (ehdr->e_machine != EM_X86_64) {
        return -6;
    }

    if (ehdr->e_phoff == 0 || ehdr->e_phnum == 0) {
        return -7;
    }

    if (ehdr->e_phentsize != sizeof(Elf64_Phdr) || ehdr->e_phoff > size ||
        ehdr->e_phnum > (size - ehdr->e_phoff) / sizeof(Elf64_Phdr)) {
        return -8;
    }

    if (ehdr->e_entry < 0x1000) {
        return -9;
    }

    return 0;
}

int elf_validate_so(const uint8_t *data, uint64_t size) {
    if (!data || size < sizeof(Elf64_Ehdr)) {
        return -1;
    }

    const Elf64_Ehdr *ehdr = (const Elf64_Ehdr *)data;

    if (ehdr->e_ident[0] != ELFMAG0 ||
        ehdr->e_ident[1] != ELFMAG1 ||
        ehdr->e_ident[2] != ELFMAG2 ||
        ehdr->e_ident[3] != ELFMAG3) {
        return -2;
    }

    if (ehdr->e_ident[4] != ELFCLASS64) {
        return -3;
    }

    if (ehdr->e_ident[5] != ELFDATA2LSB) {
        return -4;
    }

    if (ehdr->e_type != ET_DYN && ehdr->e_type != ET_EXEC) {
        return -5;
    }

    if (ehdr->e_machine != EM_X86_64) {
        return -6;
    }

    if (ehdr->e_phoff == 0 || ehdr->e_phnum == 0) {
        return -7;
    }

    if (ehdr->e_phentsize != sizeof(Elf64_Phdr) || ehdr->e_phoff > size ||
        ehdr->e_phnum > (size - ehdr->e_phoff) / sizeof(Elf64_Phdr)) {
        return -8;
    }

    return 0;
}

uint64_t elf_get_entry(const uint8_t *data) {
    if (!data) return 0;
    const Elf64_Ehdr *ehdr = (const Elf64_Ehdr *)data;
    return ehdr->e_entry;
}

static uint64_t count_loadable_pages(const uint8_t *data) {
    const Elf64_Ehdr *ehdr;
    const Elf64_Phdr *phdr;
    uint64_t total_pages;
    uint16_t i;
    uint64_t vaddr_start;
    uint64_t vaddr_end;

    ehdr = (const Elf64_Ehdr *)data;
    phdr = (const Elf64_Phdr *)(data + ehdr->e_phoff);
    total_pages = 0;

    for (i = 0; i < ehdr->e_phnum; i++) {
        if (phdr[i].p_type == PT_LOAD && phdr[i].p_memsz > 0) {
            vaddr_start = phdr[i].p_vaddr & ~0xFFFu;
            vaddr_end = (phdr[i].p_vaddr + phdr[i].p_memsz + 0xFFF) & ~0xFFFu;
            total_pages += (vaddr_end - vaddr_start) / PAGE_SIZE;
        }
    }

    return total_pages;
}

static int elf_load_to_pd_impl(uint64_t pd_phys, const uint8_t *data, uint64_t size, elf_info_t *info, uint64_t **out_pages, uint64_t *out_page_count, int allow_interp) {
    int valid;
    const Elf64_Ehdr *ehdr;
    const Elf64_Phdr *phdr;
    uint64_t estimated_pages;
    uint64_t *page_list;
    uint64_t page_index;
    uint16_t i;
    uint64_t j;
    uint64_t vaddr;
    uint64_t memsz;
    uint64_t filesz;
    uint64_t offset;
    uint64_t flags;
    uint64_t vaddr_start;
    uint64_t vaddr_end;
    uint64_t segment_pages;
    uint64_t page;
    uint64_t page_vaddr;
    uint64_t existing_phys;
    uint64_t phys;
    uint64_t pie_base;
    int is_pie;

    if (!pd_phys || !data || !info) {
        return -1;
    }

    valid = elf_validate(data, size);
    if (valid != 0) {
        return valid;
    }

    ehdr = (const Elf64_Ehdr *)data;
    phdr = (const Elf64_Phdr *)(data + ehdr->e_phoff);

    is_pie = (ehdr->e_type == ET_DYN) ? 1 : 0;
    pie_base = is_pie ? elf_random_pie_base(phdr, ehdr->e_phnum, 0, 0) : 0;
    if (elf_check_phdrs(phdr, ehdr->e_phnum, pie_base, size) != 0) {
        return -11;
    }

    info->entry_point = ehdr->e_entry + pie_base;
    info->load_base = 0xFFFFFFFFFFFFFFFFULL;
    info->load_end = 0;
    info->bss_end = 0;
    info->load_bias = pie_base;
    info->interp_entry = 0;
    info->interp_base = 0;
    info->phent = ehdr->e_phentsize;
    info->phnum = ehdr->e_phnum;
    info->phdr_vaddr = elf_program_header_vaddr(ehdr, phdr, pie_base);

    estimated_pages = count_loadable_pages(data);
    page_list = NULL;
    page_index = 0;

    if (out_pages && out_page_count) {
        page_list = (uint64_t *)kmalloc(estimated_pages * sizeof(uint64_t));
        if (!page_list) {
            return -10;
        }
        memset(page_list, 0, estimated_pages * sizeof(uint64_t));
    }

    for (i = 0; i < ehdr->e_phnum; i++) {
        if (phdr[i].p_type != PT_LOAD) {
            continue;
        }

        if (phdr[i].p_memsz == 0) {
            continue;
        }

        vaddr = phdr[i].p_vaddr + pie_base;
        memsz = phdr[i].p_memsz;
        filesz = phdr[i].p_filesz;
        offset = phdr[i].p_offset;


        flags = 0x5;
        if (phdr[i].p_flags & PF_W) {
            flags |= 0x2;
        }
        if (!(phdr[i].p_flags & PF_X) || (phdr[i].p_flags & PF_W)) {
            flags |= VMM_PTE_NX;
        }

        vaddr_start = vaddr & ~0xFFFu;
        vaddr_end = (vaddr + memsz + 0xFFF) & ~0xFFFu;
        segment_pages = (vaddr_end - vaddr_start) / PAGE_SIZE;

        for (page = 0; page < segment_pages; page++) {
            page_vaddr = vaddr_start + page * PAGE_SIZE;
            
            existing_phys = vmm_get_phys_in_pml4(pd_phys, page_vaddr);
            if (existing_phys != 0) {
                continue;
            }
            
            phys = pfa_alloc();
            if (!phys) {
                if (page_list) kfree(page_list);
                return -12;
            }

            pmm_zero_page_phys(phys);
            if (vmm_map_page_in_pml4(pd_phys, page_vaddr, phys, flags) < 0) {
                pfa_free(phys);
                if (page_list) kfree(page_list);
                return -12;
            }

            if (page_list && page_index < estimated_pages) {
                page_list[page_index++] = phys;
            }
        }

        if (filesz > 0) {
            vmm_copy_to_pml4(pd_phys, vaddr, data + offset, filesz);
        }

        if (vaddr < info->load_base) {
            info->load_base = vaddr;
        }
        if (vaddr + filesz > info->load_end) {
            info->load_end = vaddr + filesz;
        }
        if (vaddr + memsz > info->bss_end) {
            info->bss_end = vaddr + memsz;
        }
    }

    if (info->phdr_vaddr == 0 && info->load_base != 0xFFFFFFFFFFFFFFFFULL) {
        info->phnum = 0;
    }

    if (is_pie) {
        const Elf64_Dyn *dyn;
        uint64_t rela_off = 0;
        uint64_t rela_file_off = 0;
        uint64_t rela_sz = 0;
        const Elf64_Rela *rel;
        uint64_t rel_cnt;
        uint64_t ri;
        uint64_t rtype;
        uint64_t raddr;
        uint64_t rval;

        for (i = 0; i < ehdr->e_phnum; i++) {
            if (phdr[i].p_type == PT_DYNAMIC) {
                dyn = (const Elf64_Dyn *)(data + phdr[i].p_offset);
                for (j = 0; j < phdr[i].p_filesz / sizeof(Elf64_Dyn) &&
                            dyn[j].d_tag != DT_NULL; j++) {
                    if (dyn[j].d_tag == DT_RELA) {
                        rela_off = dyn[j].d_un.d_ptr;
                    } else if (dyn[j].d_tag == DT_RELASZ) {
                        rela_sz = dyn[j].d_un.d_val;
                    }
                }
                break;
            }
        }

        if (rela_sz > 0 &&
            elf_vaddr_file_offset(phdr, ehdr->e_phnum, rela_off, rela_sz,
                                  &rela_file_off) == 0 &&
            rela_file_off <= size && rela_sz <= size - rela_file_off) {
            rel = (const Elf64_Rela *)(data + rela_file_off);
            rel_cnt = rela_sz / sizeof(Elf64_Rela);
            for (ri = 0; ri < rel_cnt; ri++) {
                rtype = ELF64_R_TYPE(rel[ri].r_info);
                if (rtype == R_X86_64_RELATIVE &&
                    elf_reloc_ok(info->load_base, info->bss_end, pie_base,
                                 rel[ri].r_offset)) {
                    raddr = pie_base + rel[ri].r_offset;
                    rval = pie_base + rel[ri].r_addend;
                    vmm_copy_to_pml4(pd_phys, raddr, &rval, sizeof(uint64_t));
                }
            }
        }
    }

    if (allow_interp) {
        char *interp_path;
        int has_interp = elf_interp_path_from_mem(phdr, ehdr->e_phnum, data,
                                                  size, &interp_path);
        if (has_interp < 0) {
            if (page_list) kfree(page_list);
            return -13;
        }
        if (has_interp > 0) {
            elf_info_t interp_info;
            int interp_ret;

            memset(&interp_info, 0, sizeof(interp_info));
            interp_ret = elf_load_interp_mapped(pd_phys, interp_path,
                                                info->load_base,
                                                info->bss_end, NULL,
                                                &interp_info, &page_list,
                                                &page_index);
            kfree(interp_path);
            if (interp_ret != 0) {
                if (page_list) kfree(page_list);
                return interp_ret;
            }
            info->interp_entry = interp_info.entry_point;
            info->interp_base = interp_info.load_bias;
        }
    }

    if (out_pages) {
        *out_pages = page_list;
    } else if (page_list) {
        kfree(page_list);
    }
    if (out_page_count) {
        *out_page_count = page_index;
    }
    return 0;
}

int elf_load_to_pd(uint64_t pd_phys, const uint8_t *data, uint64_t size, elf_info_t *info, uint64_t **out_pages, uint64_t *out_page_count) {
    return elf_load_to_pd_impl(pd_phys, data, size, info, out_pages,
                               out_page_count, 1);
}

static uint64_t count_loadable_pages_from_phdr(const Elf64_Phdr *phdr, uint16_t phnum) {
    uint64_t total_pages;
    uint16_t i;
    uint64_t vaddr_start;
    uint64_t vaddr_end;

    total_pages = 0;
    for (i = 0; i < phnum; i++) {
        if (phdr[i].p_type == PT_LOAD && phdr[i].p_memsz > 0) {
            vaddr_start = phdr[i].p_vaddr & ~0xFFFu;
            vaddr_end = (phdr[i].p_vaddr + phdr[i].p_memsz + 0xFFF) & ~0xFFFu;
            total_pages += (vaddr_end - vaddr_start) / PAGE_SIZE;
        }
    }
    return total_pages;
}

static int elf_read_exact(vfs_node_t *node, uint64_t offset, uint64_t size, void *buffer) {
    uint64_t read_len;

    read_len = vfs_read(node, offset, size, (uint8_t *)buffer);
    if (read_len != size) {
        return -1;
    }
    return 0;
}

static int elf_load_node_to_pd_impl(uint64_t pd_phys, vfs_node_t *node,
                         task_file_map_list_t *file_maps, elf_info_t *info,
                         uint64_t **out_pages, uint64_t *out_page_count,
                         int allow_interp, uint64_t avoid_lo,
                         uint64_t avoid_hi) {
    Elf64_Ehdr ehdr;
    Elf64_Phdr *phdr;
    uint64_t phdr_size;
    uint64_t estimated_pages;
    uint64_t *page_list;
    uint64_t page_index;
    uint16_t i;
    uint64_t vaddr;
    uint64_t memsz;
    uint64_t filesz;
    uint64_t offset;
    uint64_t flags;
    uint64_t vaddr_start;
    uint64_t vaddr_end;
    uint64_t segment_pages;
    uint64_t page;
    uint64_t page_vaddr;
    uint64_t existing_phys;
    uint64_t phys;
    uint64_t pie_base;
    uint64_t copied;
    uint64_t chunk;
    uint8_t tmp[ELF_STREAM_CHUNK_SIZE];
    uint16_t j;
    int is_pie;
    int lazy;
    int ret;
    Elf64_Dyn dyn;
    Elf64_Rela rel;
    uint64_t rela_off;
    uint64_t rela_file_off;
    uint64_t rela_sz;
    uint64_t rel_cnt;
    uint64_t ri;
    uint64_t rtype;
    uint64_t raddr;
    uint64_t rval;
    uint64_t tmp_size;

    if (!pd_phys || !node || !info) {
        return -1;
    }
    if (node->length < sizeof(Elf64_Ehdr)) {
        return -1;
    }
    if (elf_read_exact(node, 0, sizeof(ehdr), &ehdr) != 0) {
        return -2;
    }
    if (ehdr.e_ident[0] != ELFMAG0 ||
        ehdr.e_ident[1] != ELFMAG1 ||
        ehdr.e_ident[2] != ELFMAG2 ||
        ehdr.e_ident[3] != ELFMAG3) {
        return -2;
    }
    if (ehdr.e_ident[4] != ELFCLASS64) {
        return -3;
    }
    if (ehdr.e_ident[5] != ELFDATA2LSB) {
        return -4;
    }
    if (ehdr.e_type != ET_EXEC && ehdr.e_type != ET_DYN) {
        return -5;
    }
    if (ehdr.e_machine != EM_X86_64) {
        return -6;
    }
    if (ehdr.e_phoff == 0 || ehdr.e_phnum == 0) {
        return -7;
    }
    if (ehdr.e_phentsize != sizeof(Elf64_Phdr)) {
        return -8;
    }
    phdr_size = (uint64_t)ehdr.e_phnum * sizeof(Elf64_Phdr);
    if (ehdr.e_phoff > node->length ||
        phdr_size > node->length - ehdr.e_phoff) {
        return -8;
    }
    if (ehdr.e_entry < 0x1000) {
        return -9;
    }

    phdr = (Elf64_Phdr *)kmalloc(phdr_size);
    if (!phdr) {
        return -10;
    }
    if (elf_read_exact(node, ehdr.e_phoff, phdr_size, phdr) != 0) {
        kfree(phdr);
        return -8;
    }

    is_pie = (ehdr.e_type == ET_DYN) ? 1 : 0;
    pie_base = is_pie ? elf_random_pie_base(phdr, ehdr.e_phnum, avoid_lo,
                                            avoid_hi) : 0;
    if (elf_check_phdrs(phdr, ehdr.e_phnum, pie_base, node->length) != 0) {
        kfree(phdr);
        return -11;
    }

    info->entry_point = ehdr.e_entry + pie_base;
    info->load_base = 0xFFFFFFFFFFFFFFFFULL;
    info->load_end = 0;
    info->bss_end = 0;
    info->load_bias = pie_base;
    info->interp_entry = 0;
    info->interp_base = 0;
    info->phent = ehdr.e_phentsize;
    info->phnum = ehdr.e_phnum;
    info->phdr_vaddr = elf_program_header_vaddr(&ehdr, phdr, pie_base);

    if (!is_pie && file_maps) {
        for (i = 0; i < ehdr.e_phnum; i++) {
            if (phdr[i].p_type != PT_LOAD || phdr[i].p_memsz == 0) {
                continue;
            }
            flags = 0x5;
            if (phdr[i].p_flags & PF_W) {
                flags |= 0x2;
            }
            if (task_file_map_list_add(file_maps, node, phdr[i].p_vaddr,
                                       phdr[i].p_memsz, phdr[i].p_filesz,
                                       phdr[i].p_offset, flags) != 0) {
                kfree(phdr);
                return -10;
            }
            vaddr = phdr[i].p_vaddr;
            if (vaddr < info->load_base) {
                info->load_base = vaddr;
            }
            if (vaddr + phdr[i].p_filesz > info->load_end) {
                info->load_end = vaddr + phdr[i].p_filesz;
            }
            if (vaddr + phdr[i].p_memsz > info->bss_end) {
                info->bss_end = vaddr + phdr[i].p_memsz;
            }
        }

        if (info->phdr_vaddr == 0 && info->load_base != 0xFFFFFFFFFFFFFFFFULL) {
            info->phnum = 0;
        }
        if (allow_interp) {
            char *interp_path;
            int has_interp = elf_interp_path_from_node(node, phdr,
                                                       ehdr.e_phnum,
                                                       &interp_path);
            if (has_interp < 0) {
                kfree(phdr);
                return -13;
            }
            if (has_interp > 0) {
                elf_info_t interp_info;
                uint64_t *ipages = NULL;
                uint64_t icount = 0;
                int interp_ret;

                memset(&interp_info, 0, sizeof(interp_info));
                interp_ret = elf_load_interp_mapped(
                    pd_phys, interp_path, info->load_base, info->bss_end,
                    file_maps, &interp_info, &ipages, &icount);
                kfree(interp_path);
                if (interp_ret != 0) {
                    kfree(phdr);
                    return interp_ret;
                }
                info->interp_entry = interp_info.entry_point;
                info->interp_base = interp_info.load_bias;
                if (out_pages) {
                    *out_pages = ipages;
                } else {
                    kfree(ipages);
                }
                if (out_page_count) {
                    *out_page_count = icount;
                }
            } else {
                if (out_pages) {
                    *out_pages = NULL;
                }
                if (out_page_count) {
                    *out_page_count = 0;
                }
            }
        } else {
            if (out_pages) {
                *out_pages = NULL;
            }
            if (out_page_count) {
                *out_page_count = 0;
            }
        }
        kfree(phdr);
        return 0;
    }

    estimated_pages = count_loadable_pages_from_phdr(phdr, ehdr.e_phnum);
    page_list = NULL;
    page_index = 0;
    tmp_size = sizeof(tmp);
    ret = 0;

    if (out_pages && out_page_count) {
        page_list = (uint64_t *)kmalloc(estimated_pages * sizeof(uint64_t));
        if (!page_list) {
            kfree(phdr);
            return -10;
        }
        memset(page_list, 0, estimated_pages * sizeof(uint64_t));
    }

    for (i = 0; i < ehdr.e_phnum; i++) {
        if (phdr[i].p_type != PT_LOAD || phdr[i].p_memsz == 0) {
            continue;
        }

        vaddr = phdr[i].p_vaddr + pie_base;
        memsz = phdr[i].p_memsz;
        filesz = phdr[i].p_filesz;
        offset = phdr[i].p_offset;

        flags = 0x5;
        if (phdr[i].p_flags & PF_W) {
            flags |= 0x2;
        }
        if (!(phdr[i].p_flags & PF_X) || (phdr[i].p_flags & PF_W)) {
            flags |= VMM_PTE_NX;
        }

        vaddr_start = vaddr & ~0xFFFu;
        vaddr_end = (vaddr + memsz + 0xFFF) & ~0xFFFu;
        segment_pages = (vaddr_end - vaddr_start) / PAGE_SIZE;

        lazy = 0;
        if (file_maps && !(phdr[i].p_flags & PF_W)) {
            for (j = 0; j < ehdr.e_phnum; j++) {
                if (j == i || phdr[j].p_type != PT_LOAD ||
                    !phdr[j].p_memsz) continue;
                if (((phdr[j].p_vaddr + pie_base) & ~0xFFFULL) < vaddr_end &&
                    vaddr_start < ((phdr[j].p_vaddr + pie_base +
                                    phdr[j].p_memsz + 0xFFF) & ~0xFFFULL))
                    break;
            }
            lazy = j == ehdr.e_phnum;
        }
        if (lazy) {
            if (task_file_map_list_add(file_maps, node, vaddr, memsz, filesz,
                                       offset, flags & ~VMM_PTE_NX) != 0) {
                ret = -10;
                break;
            }
            segment_pages = 0;
        }

        for (page = 0; page < segment_pages; page++) {
            page_vaddr = vaddr_start + page * PAGE_SIZE;
            existing_phys = vmm_get_phys_in_pml4(pd_phys, page_vaddr);
            if (existing_phys != 0) {
                continue;
            }
            phys = pfa_alloc();
            if (!phys) {
                ret = -12;
                break;
            }
            pmm_zero_page_phys(phys);
            if (vmm_map_page_in_pml4(pd_phys, page_vaddr, phys, flags) < 0) {
                pfa_free(phys);
                ret = -12;
                break;
            }
            if (page_list && page_index < estimated_pages) {
                page_list[page_index++] = phys;
            }
        }
        if (ret != 0) {
            break;
        }

        copied = lazy ? filesz : 0;
        while (copied < filesz) {
            chunk = filesz - copied;
            if (chunk > tmp_size) {
                chunk = tmp_size;
            }
            if (elf_read_exact(node, offset + copied, chunk, tmp) != 0) {
                ret = -11;
                break;
            }
            vmm_copy_to_pml4(pd_phys, vaddr + copied, tmp, chunk);
            copied += chunk;
        }
        if (ret != 0) {
            break;
        }

        if (vaddr < info->load_base) {
            info->load_base = vaddr;
        }
        if (vaddr + filesz > info->load_end) {
            info->load_end = vaddr + filesz;
        }
        if (vaddr + memsz > info->bss_end) {
            info->bss_end = vaddr + memsz;
        }
    }

    if (ret == 0 && info->phdr_vaddr == 0 && info->load_base != 0xFFFFFFFFFFFFFFFFULL) {
        info->phnum = 0;
    }

    if (ret == 0 && is_pie) {
        rela_off = 0;
        rela_sz = 0;
        for (i = 0; i < ehdr.e_phnum; i++) {
            if (phdr[i].p_type == PT_DYNAMIC) {
                copied = 0;
                while (copied + sizeof(Elf64_Dyn) <= phdr[i].p_filesz) {
                    if (elf_read_exact(node, phdr[i].p_offset + copied, sizeof(dyn), &dyn) != 0) {
                        ret = -11;
                        break;
                    }
                    if (dyn.d_tag == DT_NULL) {
                        break;
                    }
                    if (dyn.d_tag == DT_RELA) {
                        rela_off = dyn.d_un.d_ptr;
                    } else if (dyn.d_tag == DT_RELASZ) {
                        rela_sz = dyn.d_un.d_val;
                    }
                    copied += sizeof(Elf64_Dyn);
                }
                break;
            }
        }
        rela_file_off = 0;
        if (ret == 0 && rela_sz > 0 &&
            elf_vaddr_file_offset(phdr, ehdr.e_phnum, rela_off, rela_sz,
                                  &rela_file_off) == 0 &&
            rela_file_off <= node->length &&
            rela_sz <= node->length - rela_file_off) {
            rel_cnt = rela_sz / sizeof(Elf64_Rela);
            for (ri = 0; ri < rel_cnt; ri += chunk) {
                chunk = rel_cnt - ri;
                if (chunk > tmp_size / sizeof(Elf64_Rela))
                    chunk = tmp_size / sizeof(Elf64_Rela);
                if (elf_read_exact(node,
                                   rela_file_off + ri * sizeof(Elf64_Rela),
                                   chunk * sizeof(Elf64_Rela), tmp) != 0) {
                    ret = -11;
                    break;
                }
                for (page = 0; page < chunk; page++) {
                    memcpy(&rel, tmp + page * sizeof(rel), sizeof(rel));
                    rtype = ELF64_R_TYPE(rel.r_info);
                    raddr = pie_base + rel.r_offset;
                    if (rtype != R_X86_64_RELATIVE ||
                        !elf_reloc_ok(info->load_base, info->bss_end,
                                      pie_base, rel.r_offset) ||
                        !vmm_get_phys_in_pml4(pd_phys, raddr & ~0xFFFULL) ||
                        !vmm_get_phys_in_pml4(pd_phys,
                                              (raddr + 7) & ~0xFFFULL))
                        continue;
                    rval = pie_base + rel.r_addend;
                    vmm_copy_to_pml4(pd_phys, raddr, &rval, sizeof(uint64_t));
                }
            }
        }
    }

    if (ret == 0 && allow_interp) {
        char *interp_path;
        int has_interp = elf_interp_path_from_node(node, phdr, ehdr.e_phnum,
                                                   &interp_path);
        if (has_interp < 0) {
            ret = -13;
        } else if (has_interp > 0) {
            elf_info_t interp_info;
            int interp_ret;

            memset(&interp_info, 0, sizeof(interp_info));
            interp_ret = elf_load_interp_mapped(pd_phys, interp_path,
                                                info->load_base,
                                                info->bss_end, file_maps,
                                                &interp_info, &page_list,
                                                &page_index);
            kfree(interp_path);
            if (interp_ret != 0) {
                ret = interp_ret;
            } else {
                info->interp_entry = interp_info.entry_point;
                info->interp_base = interp_info.load_bias;
            }
        }
    }

    if (ret != 0) {
        if (page_list) kfree(page_list);
        kfree(phdr);
        return ret;
    }

    if (out_pages) {
        *out_pages = page_list;
    } else if (page_list) {
        kfree(page_list);
    }
    if (out_page_count) {
        *out_page_count = page_index;
    }

    kfree(phdr);
    return 0;
}

int elf_load_node_to_pd(uint64_t pd_phys, vfs_node_t *node,
                        task_file_map_list_t *file_maps, elf_info_t *info,
                        uint64_t **out_pages, uint64_t *out_page_count) {
    return elf_load_node_to_pd_impl(pd_phys, node, file_maps, info, out_pages,
                                    out_page_count, 1, 0, 0);
}

static int strcmp_local(const char *s1, const char *s2) {
    while (*s1 && *s1 == *s2) {
        s1++;
        s2++;
    }
    return *(unsigned char *)s1 - *(unsigned char *)s2;
}

int elf_so_mapping_span(const uint8_t *data, uint64_t size,
                        uint64_t *out_span) {
    const Elf64_Ehdr *ehdr;
    const Elf64_Phdr *phdr;
    uint64_t end;
    uint64_t segment_end;
    uint16_t index;
    int valid;

    if (!out_span) return -1;
    valid = elf_validate_so(data, size);
    if (valid != 0) return valid;
    ehdr = (const Elf64_Ehdr *)data;
    phdr = (const Elf64_Phdr *)(data + ehdr->e_phoff);
    end = 0;
    for (index = 0; index < ehdr->e_phnum; index++) {
        if (phdr[index].p_type != PT_LOAD || phdr[index].p_memsz == 0)
            continue;
        if (phdr[index].p_vaddr > UINT64_MAX - phdr[index].p_memsz)
            return -1;
        segment_end = phdr[index].p_vaddr + phdr[index].p_memsz;
        if (segment_end > end) end = segment_end;
    }
    if (end == 0 || end > UINT64_MAX - (PAGE_SIZE - 1)) return -1;
    *out_span = (end + PAGE_SIZE - 1) & ~(PAGE_SIZE - 1);
    return 0;
}

void elf_free_needed(dl_handle_t *handle) {
    uint64_t index;

    if (!handle || !handle->needed) return;
    for (index = 0; index < handle->needed_count; index++) {
        if (handle->needed[index]) kfree(handle->needed[index]);
    }
    kfree(handle->needed);
    handle->needed = NULL;
    handle->needed_count = 0;
}

static int elf_collect_needed(const uint8_t *data, uint64_t size,
                              const Elf64_Ehdr *ehdr,
                              const Elf64_Phdr *phdr,
                              dl_handle_t *handle) {
    const Elf64_Dyn *dyn;
    uint64_t dyn_count;
    uint64_t dyn_index;
    uint64_t strtab_offset;
    uint64_t strtab_size;
    uint64_t needed_count;
    uint64_t needed_index;
    uint64_t string_offset;
    uint64_t string_index;
    uint64_t string_length;
    uint16_t i;

    handle->needed = NULL;
    handle->needed_count = 0;
    for (i = 0; i < ehdr->e_phnum; i++) {
        if (phdr[i].p_type != PT_DYNAMIC) continue;
        if (phdr[i].p_offset > size ||
            phdr[i].p_filesz > size - phdr[i].p_offset) return -1;
        dyn = (const Elf64_Dyn *)(data + phdr[i].p_offset);
        dyn_count = phdr[i].p_filesz / sizeof(Elf64_Dyn);
        strtab_offset = 0;
        strtab_size = 0;
        for (dyn_index = 0; dyn_index < dyn_count; dyn_index++) {
            if (dyn[dyn_index].d_tag == DT_NULL) break;
            if (dyn[dyn_index].d_tag == DT_STRTAB) {
                strtab_offset = dyn[dyn_index].d_un.d_ptr;
            } else if (dyn[dyn_index].d_tag == DT_STRSZ) {
                strtab_size = dyn[dyn_index].d_un.d_val;
            }
        }
        if (strtab_offset == 0 || strtab_offset >= size ||
            strtab_size == 0) return 0;
        if (strtab_size > size - strtab_offset) {
            strtab_size = size - strtab_offset;
        }
        needed_count = 0;
        for (dyn_index = 0; dyn_index < dyn_count; dyn_index++) {
            if (dyn[dyn_index].d_tag == DT_NULL) break;
            if (dyn[dyn_index].d_tag == DT_NEEDED &&
                dyn[dyn_index].d_un.d_val < strtab_size) {
                if (needed_count == UINT64_MAX) return -1;
                needed_count++;
            }
        }
        if (needed_count == 0) return 0;
        if (needed_count > SIZE_MAX / sizeof(*handle->needed)) return -1;
        handle->needed = (char **)kmalloc(
            (size_t)needed_count * sizeof(*handle->needed));
        if (!handle->needed) return -1;
        memset(handle->needed, 0,
               (size_t)needed_count * sizeof(*handle->needed));
        needed_index = 0;
        for (dyn_index = 0; dyn_index < dyn_count; dyn_index++) {
            if (dyn[dyn_index].d_tag == DT_NULL) break;
            if (dyn[dyn_index].d_tag != DT_NEEDED ||
                dyn[dyn_index].d_un.d_val >= strtab_size) continue;
            string_offset = strtab_offset + dyn[dyn_index].d_un.d_val;
            string_length = 0;
            while (dyn[dyn_index].d_un.d_val + string_length < strtab_size &&
                   data[string_offset + string_length]) string_length++;
            if (dyn[dyn_index].d_un.d_val + string_length >= strtab_size ||
                string_length == SIZE_MAX) {
                elf_free_needed(handle);
                return -1;
            }
            handle->needed[needed_index] =
                (char *)kmalloc((size_t)string_length + 1);
            if (!handle->needed[needed_index]) {
                elf_free_needed(handle);
                return -1;
            }
            for (string_index = 0; string_index <= string_length;
                 string_index++)
                handle->needed[needed_index][string_index] =
                    (char)data[string_offset + string_index];
            needed_index++;
            handle->needed_count = needed_index;
        }
        return 0;
    }
    return 0;
}

int elf_load_so(uint64_t pd_phys, const uint8_t *data, uint64_t size, uint64_t base_addr, dl_handle_t *handle) {
    int valid;
    const Elf64_Ehdr *ehdr;
    const Elf64_Phdr *phdr;
    uint64_t load_start;
    uint64_t load_end_val;
    uint16_t i;
    uint64_t seg_end;
    uint64_t total_size;
    uint64_t total_pages;
    uint64_t vaddr;
    uint64_t memsz;
    uint64_t filesz;
    uint64_t offset;
    uint64_t flags;
    uint64_t vaddr_start;
    uint64_t vaddr_end;
    uint64_t segment_pages;
    uint64_t page;
    uint64_t page_vaddr;
    uint64_t phys;
    const Elf64_Shdr *shdr;
    uint64_t sym_count;
    const Elf64_Shdr *strtab_sh;

    const Elf64_Dyn *dyn;
    uint64_t rel_offset;
    uint64_t rel_size;
    const Elf64_Rela *rel;
    uint64_t rel_count;
    uint64_t r;
    uint64_t type;
    uint64_t addr;
    uint64_t value;
    uint64_t dyn_count;
    uint64_t dyn_index;

    if (!pd_phys || !data || !handle) {
        return -1;
    }

    valid = elf_validate_so(data, size);
    if (valid != 0) {
        return valid;
    }

    ehdr = (const Elf64_Ehdr *)data;
    phdr = (const Elf64_Phdr *)(data + ehdr->e_phoff);
    if (elf_check_phdrs(phdr, ehdr->e_phnum, base_addr, size) != 0) {
        return -10;
    }

    load_start = 0xFFFFFFFFFFFFFFFFULL;
    load_end_val = 0;

    for (i = 0; i < ehdr->e_phnum; i++) {
        if (phdr[i].p_type == PT_LOAD && phdr[i].p_memsz > 0) {
            if (phdr[i].p_vaddr < load_start) {
                load_start = phdr[i].p_vaddr;
            }
            seg_end = phdr[i].p_vaddr + phdr[i].p_memsz;
            if (seg_end > load_end_val) {
                load_end_val = seg_end;
            }
        }
    }

    if (load_start == 0xFFFFFFFFFFFFFFFFULL) {
        return -10;
    }

    total_size = load_end_val - load_start;
    if (total_size > UINT64_MAX - (PAGE_SIZE - 1)) return -10;
    total_pages = (((load_end_val + PAGE_SIZE - 1) & ~(PAGE_SIZE - 1)) -
                   (load_start & ~(PAGE_SIZE - 1))) / PAGE_SIZE;
    if (total_pages == 0 ||
        total_pages > SIZE_MAX / sizeof(uint64_t)) return -10;

    if (elf_collect_needed(data, size, ehdr, phdr, handle) != 0) {
        return -14;
    }

    handle->pages = (uint64_t *)kmalloc(total_pages * sizeof(uint64_t));
    if (!handle->pages) {
        elf_free_needed(handle);
        return -11;
    }
    memset(handle->pages, 0, total_pages * sizeof(uint64_t));
    handle->page_count = 0;

    for (i = 0; i < ehdr->e_phnum; i++) {
        if (phdr[i].p_type != PT_LOAD || phdr[i].p_memsz == 0) {
            continue;
        }

        vaddr = base_addr + phdr[i].p_vaddr;
        memsz = phdr[i].p_memsz;
        filesz = phdr[i].p_filesz;
        offset = phdr[i].p_offset;

        flags = 0x5;
        if (phdr[i].p_flags & PF_W) {
            flags |= 0x2;
        }
        if (!(phdr[i].p_flags & PF_X) || (phdr[i].p_flags & PF_W)) {
            flags |= VMM_PTE_NX;
        }

        vaddr_start = vaddr & ~0xFFFu;
        vaddr_end = (vaddr + memsz + 0xFFF) & ~0xFFFu;
        segment_pages = (vaddr_end - vaddr_start) / PAGE_SIZE;

        for (page = 0; page < segment_pages; page++) {
            page_vaddr = vaddr_start + page * PAGE_SIZE;
            if (handle->page_count >= total_pages ||
                vmm_get_phys_in_pml4(pd_phys, page_vaddr)) continue;
            phys = pfa_alloc();
            if (!phys) {
                kfree(handle->pages);
                handle->pages = NULL;
                elf_free_needed(handle);
                return -13;
            }

            pmm_zero_page_phys(phys);
            if (vmm_map_page_in_pml4(pd_phys, page_vaddr, phys, flags) != 0) {
                pfa_free(phys);
                goto fail_map;
            }
            handle->pages[handle->page_count++] = phys;
        }

        if (filesz > 0) {
            vmm_copy_to_pml4(pd_phys, vaddr, data + offset, filesz);
            if (!vmm_get_phys_in_pml4(pd_phys, vaddr)) goto fail_map;
        }
    }

    if (0) {
fail_map:
        for (i = 0; i < ehdr->e_phnum; i++) {
            uint64_t fphys;
            if (phdr[i].p_type != PT_LOAD || phdr[i].p_memsz == 0) continue;
            vaddr_start = (base_addr + phdr[i].p_vaddr) & ~0xFFFu;
            vaddr_end = (base_addr + phdr[i].p_vaddr + phdr[i].p_memsz + 0xFFF) & ~0xFFFu;
            for (page_vaddr = vaddr_start; page_vaddr < vaddr_end; page_vaddr += PAGE_SIZE) {
                fphys = vmm_unmap_page_in_pml4(pd_phys, page_vaddr);
                if (fphys) pfa_free(fphys);
            }
        }
        kfree(handle->pages);
        handle->pages = NULL;
        handle->page_count = 0;
        elf_free_needed(handle);
        return -13;
    }

    handle->load_base = base_addr;
    handle->load_size = total_size;

    handle->symtab = NULL;
    handle->symtab_count = 0;
    handle->strtab = NULL;
    handle->strtab_size = 0;
    handle->symtab2 = NULL;
    handle->symtab2_count = 0;
    handle->strtab2 = NULL;
    handle->strtab2_size = 0;
    handle->init_array_vaddr = 0;
    handle->init_array_size = 0;
    handle->fini_array_vaddr = 0;
    handle->fini_array_size = 0;
    handle->init_func = 0;
    handle->fini_func = 0;

    if (ehdr->e_shoff && ehdr->e_shnum && ehdr->e_shoff <= size &&
        ehdr->e_shnum <= (size - ehdr->e_shoff) / sizeof(Elf64_Shdr)) {
        shdr = (const Elf64_Shdr *)(data + ehdr->e_shoff);
        
        for (i = 0; i < ehdr->e_shnum; i++) {
            if (shdr[i].sh_type == SHT_DYNSYM) {
                if (shdr[i].sh_offset <= size &&
                    shdr[i].sh_size <= size - shdr[i].sh_offset) {
                    sym_count = shdr[i].sh_size / sizeof(Elf64_Sym);
                    handle->symtab = (Elf64_Sym *)kmalloc(shdr[i].sh_size);
                    if (handle->symtab) {
                        memcpy(handle->symtab, data + shdr[i].sh_offset, shdr[i].sh_size);
                        handle->symtab_count = sym_count;
                        
                        if (shdr[i].sh_link < ehdr->e_shnum) {
                            strtab_sh = &shdr[shdr[i].sh_link];
                            if (strtab_sh->sh_offset <= size &&
                                strtab_sh->sh_size <= size - strtab_sh->sh_offset) {
                                handle->strtab = (char *)kmalloc(strtab_sh->sh_size);
                                if (handle->strtab) {
                                    memcpy(handle->strtab, data + strtab_sh->sh_offset, strtab_sh->sh_size);
                                    handle->strtab_size = strtab_sh->sh_size;
                                }
                            }
                        }
                    }
                }
            } else if (shdr[i].sh_type == SHT_SYMTAB) {
                if (shdr[i].sh_offset <= size &&
                    shdr[i].sh_size <= size - shdr[i].sh_offset) {
                    sym_count = shdr[i].sh_size / sizeof(Elf64_Sym);
                    handle->symtab2 = (Elf64_Sym *)kmalloc(shdr[i].sh_size);
                    if (handle->symtab2) {
                        memcpy(handle->symtab2, data + shdr[i].sh_offset, shdr[i].sh_size);
                        handle->symtab2_count = sym_count;
                        
                        if (shdr[i].sh_link < ehdr->e_shnum) {
                            strtab_sh = &shdr[shdr[i].sh_link];
                            if (strtab_sh->sh_offset <= size &&
                                strtab_sh->sh_size <= size - strtab_sh->sh_offset) {
                                handle->strtab2 = (char *)kmalloc(strtab_sh->sh_size);
                                if (handle->strtab2) {
                                    memcpy(handle->strtab2, data + strtab_sh->sh_offset, strtab_sh->sh_size);
                                    handle->strtab2_size = strtab_sh->sh_size;
                                }
                            }
                        }
                    }
                }
            }
        }
    }

    for (i = 0; i < ehdr->e_phnum; i++) {
        if (phdr[i].p_type == PT_DYNAMIC) {
            dyn = (const Elf64_Dyn *)(data + phdr[i].p_offset);
            rel_offset = 0;
            rel_size = 0;
            dyn_count = phdr[i].p_filesz / sizeof(Elf64_Dyn);

            for (dyn_index = 0; dyn_index < dyn_count; dyn_index++) {
                if (dyn[dyn_index].d_tag == DT_NULL) break;
                if (dyn[dyn_index].d_tag == DT_RELA) {
                    rel_offset = dyn[dyn_index].d_un.d_ptr;
                } else if (dyn[dyn_index].d_tag == DT_RELASZ) {
                    rel_size = dyn[dyn_index].d_un.d_val;
                } else if (dyn[dyn_index].d_tag == DT_INIT) {
                    handle->init_func = base_addr + dyn[dyn_index].d_un.d_ptr;
                } else if (dyn[dyn_index].d_tag == DT_FINI) {
                    handle->fini_func = base_addr + dyn[dyn_index].d_un.d_ptr;
                } else if (dyn[dyn_index].d_tag == DT_INIT_ARRAY) {
                    handle->init_array_vaddr = base_addr + dyn[dyn_index].d_un.d_ptr;
                } else if (dyn[dyn_index].d_tag == DT_INIT_ARRAYSZ) {
                    handle->init_array_size = dyn[dyn_index].d_un.d_val;
                } else if (dyn[dyn_index].d_tag == DT_FINI_ARRAY) {
                    handle->fini_array_vaddr = base_addr + dyn[dyn_index].d_un.d_ptr;
                } else if (dyn[dyn_index].d_tag == DT_FINI_ARRAYSZ) {
                    handle->fini_array_size = dyn[dyn_index].d_un.d_val;
                }
            }
            
            if (rel_size > 0 && rel_offset < size &&
                rel_size <= size - rel_offset) {
                rel = (const Elf64_Rela *)(data + rel_offset);
                rel_count = rel_size / sizeof(Elf64_Rela);
                
                for (r = 0; r < rel_count; r++) {
                    type = ELF64_R_TYPE(rel[r].r_info);
                    if (type == R_X86_64_RELATIVE &&
                        elf_reloc_ok(base_addr + load_start,
                                     base_addr + load_end_val, base_addr,
                                     rel[r].r_offset)) {
                        addr = base_addr + rel[r].r_offset;
                        value = base_addr + rel[r].r_addend;
                        vmm_copy_to_pml4(pd_phys, addr, &value, sizeof(uint64_t));
                    }
                }
            }

            break;
        }
    }

    handle->file_data = (uint8_t *)kmalloc(size);
    if (handle->file_data) {
        memcpy(handle->file_data, data, size);
        handle->file_size = size;
    } else {
        handle->file_size = 0;
    }

    return 0;
}

int elf_relocate_so(uint64_t pd_phys, dl_handle_t *handle, dl_handle_t *all_handles, int num_handles) {
    const Elf64_Ehdr *ehdr;
    const Elf64_Phdr *phdr;
    const Elf64_Dyn *dyn;
    const Elf64_Rela *rel;
    const Elf64_Sym *sym;
    uint64_t rela_offset;
    uint64_t rela_size;
    uint64_t jmprel_offset;
    uint64_t jmprel_size;
    uint64_t rel_count;
    uint64_t r;
    uint64_t type;
    uint64_t sym_idx;
    uint64_t addr;
    uint64_t value;
    const char *sym_name;
    uint64_t resolved;
    int h;
    uint16_t i;
    const uint8_t *data;
    uint64_t size;
    uint64_t base;
    uint64_t span;

    if (!handle || !handle->file_data || handle->file_size == 0) return -1;

    data = handle->file_data;
    size = handle->file_size;
    base = handle->load_base;
    if (elf_so_mapping_span(data, size, &span) != 0) return -1;

    ehdr = (const Elf64_Ehdr *)data;
    phdr = (const Elf64_Phdr *)(data + ehdr->e_phoff);

    rela_offset = 0;
    rela_size = 0;
    jmprel_offset = 0;
    jmprel_size = 0;

    for (i = 0; i < ehdr->e_phnum; i++) {
        if (phdr[i].p_type == PT_DYNAMIC) {
            dyn = (const Elf64_Dyn *)(data + phdr[i].p_offset);
            for (r = 0; r < phdr[i].p_filesz / sizeof(Elf64_Dyn) &&
                        dyn[r].d_tag != DT_NULL; r++) {
                if (dyn[r].d_tag == DT_RELA)
                    rela_offset = dyn[r].d_un.d_ptr;
                else if (dyn[r].d_tag == DT_RELASZ)
                    rela_size = dyn[r].d_un.d_val;
                else if (dyn[r].d_tag == DT_JMPREL)
                    jmprel_offset = dyn[r].d_un.d_ptr;
                else if (dyn[r].d_tag == DT_PLTRELSZ)
                    jmprel_size = dyn[r].d_un.d_val;
            }
            break;
        }
    }

    if (rela_size > size || rela_offset > size - rela_size) rela_size = 0;
    if (jmprel_size > size || jmprel_offset > size - jmprel_size)
        jmprel_size = 0;

    if (rela_size > 0) {
        rel = (const Elf64_Rela *)(data + rela_offset);
        rel_count = rela_size / sizeof(Elf64_Rela);
        for (r = 0; r < rel_count; r++) {
            type = ELF64_R_TYPE(rel[r].r_info);
            sym_idx = ELF64_R_SYM(rel[r].r_info);
            addr = base + rel[r].r_offset;
            if (!elf_reloc_ok(base, base + span, 0, addr))
                continue;
            if (type == R_X86_64_RELATIVE) {
                value = base + rel[r].r_addend;
                vmm_copy_to_pml4(pd_phys, addr, &value, sizeof(uint64_t));
            } else if (type == R_X86_64_GLOB_DAT || type == R_X86_64_64 || type == R_X86_64_JUMP_SLOT) {
                if (handle->symtab && sym_idx < handle->symtab_count && handle->strtab &&
                    handle->symtab[sym_idx].st_name < handle->strtab_size) {
                    sym = &handle->symtab[sym_idx];
                    sym_name = handle->strtab + sym->st_name;
                    resolved = 0;
                    for (h = 0; h < num_handles && resolved == 0; h++) {
                        if (all_handles[h].in_use && &all_handles[h] != handle)
                            resolved = elf_so_find_symbol(&all_handles[h], sym_name);
                    }
                    if (resolved == 0 && sym->st_value != 0)
                        resolved = base + sym->st_value;
                    if (resolved != 0) {
                        if (type == R_X86_64_64)
                            resolved += (uint64_t)rel[r].r_addend;
                        vmm_copy_to_pml4(pd_phys, addr, &resolved, sizeof(uint64_t));
                    }
                }
            }
        }
    }

    if (jmprel_size > 0) {
        rel = (const Elf64_Rela *)(data + jmprel_offset);
        rel_count = jmprel_size / sizeof(Elf64_Rela);
        for (r = 0; r < rel_count; r++) {
            type = ELF64_R_TYPE(rel[r].r_info);
            sym_idx = ELF64_R_SYM(rel[r].r_info);
            addr = base + rel[r].r_offset;
            if (!elf_reloc_ok(base, base + span, 0, addr))
                continue;
            if (type == R_X86_64_JUMP_SLOT) {
                if (handle->symtab && sym_idx < handle->symtab_count && handle->strtab &&
                    handle->symtab[sym_idx].st_name < handle->strtab_size) {
                    sym = &handle->symtab[sym_idx];
                    sym_name = handle->strtab + sym->st_name;
                    resolved = 0;
                    for (h = 0; h < num_handles && resolved == 0; h++) {
                        if (all_handles[h].in_use && &all_handles[h] != handle)
                            resolved = elf_so_find_symbol(&all_handles[h], sym_name);
                    }
                    if (resolved == 0 && sym->st_value != 0)
                        resolved = base + sym->st_value;
                    if (resolved != 0)
                        vmm_copy_to_pml4(pd_phys, addr, &resolved, sizeof(uint64_t));
                }
            }
        }
    }

    return 0;
}

uint64_t elf_so_find_symbol(dl_handle_t *handle, const char *name) {
    uint64_t i;
    Elf64_Sym *sym;
    uint8_t bind;
    uint8_t type;
    const char *sym_name;

    if (!handle || !name) {
        return 0;
    }

    if (handle->symtab && handle->strtab) {
        for (i = 0; i < handle->symtab_count; i++) {
            sym = &handle->symtab[i];
            
            if (sym->st_name >= handle->strtab_size) {
                continue;
            }
            
            bind = ELF64_ST_BIND(sym->st_info);
            type = ELF64_ST_TYPE(sym->st_info);
            
            if ((bind == STB_GLOBAL || bind == STB_WEAK) && 
                (type == STT_FUNC || type == STT_OBJECT || type == STT_NOTYPE) &&
                sym->st_value != 0) {
                
                sym_name = handle->strtab + sym->st_name;
                if (strcmp_local(sym_name, name) == 0) {
                    return handle->load_base + sym->st_value;
                }
            }
        }
    }

    if (handle->symtab2 && handle->strtab2) {
        for (i = 0; i < handle->symtab2_count; i++) {
            sym = &handle->symtab2[i];
            
            if (sym->st_name >= handle->strtab2_size) {
                continue;
            }
            
            bind = ELF64_ST_BIND(sym->st_info);
            type = ELF64_ST_TYPE(sym->st_info);
            
            if ((bind == STB_GLOBAL || bind == STB_WEAK) && 
                (type == STT_FUNC || type == STT_OBJECT || type == STT_NOTYPE) &&
                sym->st_value != 0) {
                
                sym_name = handle->strtab2 + sym->st_name;
                if (strcmp_local(sym_name, name) == 0) {
                    return handle->load_base + sym->st_value;
                }
            }
        }
    }

    return 0;
}
