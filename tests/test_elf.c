#include <lebirun/elf.h>

#include "host.h"

typedef struct {
    Elf64_Ehdr header;
    Elf64_Phdr segments[2];
} image_t;

static image_t make_image(void)
{
    image_t image = {
        .header = {
            .e_ident = {ELFMAG0, ELFMAG1, ELFMAG2, ELFMAG3, ELFCLASS64, ELFDATA2LSB},
            .e_type = ET_EXEC, .e_machine = EM_X86_64, .e_entry = 0x401000,
            .e_phoff = sizeof(Elf64_Ehdr), .e_phentsize = sizeof(Elf64_Phdr), .e_phnum = 2
        },
        .segments = {
            {.p_type = PT_LOAD, .p_vaddr = 0x1000, .p_memsz = 0x1000},
            {.p_type = PT_LOAD, .p_vaddr = 0x3690, .p_memsz = 0x1000}
        }
    };

    return image;
}

static void test_elf_header_validation(void)
{
    image_t image = make_image();
    const uint8_t *data = (const uint8_t *)&image;

    assert(elf_validate(data, sizeof(image)) == 0);
    assert(elf_get_entry(data) == 0x401000);
    assert(elf_validate(data, sizeof(image) - 1) == -8);
    image.header.e_machine = 0;
    assert(elf_validate(data, sizeof(image)) == -6);
    image.header.e_machine = EM_X86_64;
    image.header.e_entry = 0;
    assert(elf_validate(data, sizeof(image)) == -9);
}

static void test_shared_object_mapping_span(void)
{
    image_t image = make_image();
    const uint8_t *data = (const uint8_t *)&image;
    uint64_t span;

    image.header.e_type = ET_DYN;
    image.header.e_entry = 0;
    assert(elf_validate_so(data, sizeof(image)) == 0);
    assert(elf_so_mapping_span(data, sizeof(image), &span) == 0 && span == 0x5000);
    image.segments[1].p_vaddr = UINT64_MAX - 0x100;
    assert(elf_so_mapping_span(data, sizeof(image), &span) == -1);
}

int main(void)
{
    RUN(test_elf_header_validation);
    RUN(test_shared_object_mapping_span);
    return 0;
}
