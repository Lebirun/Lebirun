#include <lebirun/psf.h>

#include "host.h"

static void test_bundled_font(void)
{
    uint8_t bytes[16384];
    psf_font_t font;
    FILE *file;
    size_t size;

    file = fopen("kernel/fonts/unifont.psf", "rb");
    assert(file);
    size = fread(bytes, 1, sizeof(bytes), file);
    assert(!ferror(file) && feof(file));
    assert(fclose(file) == 0);
    assert(psf_load(bytes, size, &font) == 0);
    assert(font.version == 1 && font.width == 8 && font.height == 16);
    assert(font.numglyph == 512 && font.unicode_table_size > 0);
    assert(psf_get_glyph(&font, 'A') == bytes + sizeof(psf1_header_t) + 'A' * 16);
    assert(psf_get_glyph(&font, 512) == psf_get_glyph(&font, 0));
    psf_free(&font);
}

static void test_psf2_glyph_boundaries(void)
{
    const struct {
        psf2_header_t header;
        uint8_t glyphs[4];
    } image = {
        {.magic = 0x864ab572, .headersize = sizeof(psf2_header_t),
         .numglyph = 2, .bytesperglyph = 2, .height = 1, .width = 9},
        {0x42, 0, 0x81, 0}
    };
    psf_font_t font;

    assert(psf_load(&image, sizeof(image), &font) == 0);
    assert(font.version == 2 && font.width == 9 && font.height == 1);
    assert(psf_get_glyph(&font, 1)[0] == 0x81);
    assert(psf_load(&image, sizeof(image) - 1, &font) == -1);
}

int main(void)
{
    RUN(test_bundled_font);
    RUN(test_psf2_glyph_boundaries);
    return 0;
}
