#include <lebirun/psf.h>
#include <lebirun/mem_map.h>
#include <lebirun/common.h>
#include <string.h>
#include <stdio.h>

static int KERNEL_EARLY_INIT psf1_load(const void *data, size_t size, psf_font_t *font) {
    const psf1_header_t *hdr;
    size_t glyph_data_size;

    hdr = (const psf1_header_t *)data;
    
    if (size < sizeof(psf1_header_t)) {
        return -1;
    }
    
    if (hdr->magic[0] != PSF1_MAGIC0 || hdr->magic[1] != PSF1_MAGIC1) {
        return -1;
    }
    
    if (!hdr->charsize) return -1;
    font->version = 1;
    font->width = 8;
    font->height = hdr->charsize;
    font->bytesperglyph = hdr->charsize;
    font->numglyph = (hdr->mode & PSF1_MODE512) ? 512 : 256;
    
    glyph_data_size = font->numglyph * font->bytesperglyph;
    if (size < sizeof(psf1_header_t) + glyph_data_size) {
        return -1;
    }
    
    font->glyphs = (uint8_t *)data + sizeof(psf1_header_t);
    font->owns_data = 0;
    
    if (hdr->mode & (PSF1_MODEHASTAB | PSF1_MODEHASSEQ)) {
        font->unicode_table = (uint16_t *)((uint8_t *)data + sizeof(psf1_header_t) + glyph_data_size);
        font->unicode_table_size = size - sizeof(psf1_header_t) - glyph_data_size;
    } else {
        font->unicode_table = 0;
        font->unicode_table_size = 0;
    }
    
    return 0;
}

static int KERNEL_EARLY_INIT psf2_load(const void *data, size_t size, psf_font_t *font) {
    const psf2_header_t *hdr;
    uint8_t *magic;
    size_t glyph_data_size;

    hdr = (const psf2_header_t *)data;
    
    if (size < sizeof(psf2_header_t)) {
        return -1;
    }
    
    magic = (uint8_t *)&hdr->magic;
    if (magic[0] != PSF2_MAGIC0 || magic[1] != PSF2_MAGIC1 ||
        magic[2] != PSF2_MAGIC2 || magic[3] != PSF2_MAGIC3) {
        return -1;
    }
    
    font->version = 2;
    font->width = hdr->width;
    font->height = hdr->height;
    font->bytesperglyph = hdr->bytesperglyph;
    font->numglyph = hdr->numglyph;
    
    if (hdr->version || !font->width || !font->height ||
        (font->width + 7) / 8 > font->bytesperglyph / font->height ||
        hdr->headersize < sizeof(*hdr) || hdr->headersize > size || !font->bytesperglyph ||
        !font->numglyph || font->numglyph > (size - hdr->headersize) / font->bytesperglyph)
        return -1;
    glyph_data_size = font->numglyph * font->bytesperglyph;
    if (size < hdr->headersize + glyph_data_size) {
        return -1;
    }
    
    font->glyphs = (uint8_t *)data + hdr->headersize;
    font->owns_data = 0;
    
    if (hdr->flags & PSF2_HAS_UNICODE_TABLE) {
        font->unicode_table = (uint16_t *)((uint8_t *)data + hdr->headersize + glyph_data_size);
        font->unicode_table_size = size - hdr->headersize - glyph_data_size;
    } else {
        font->unicode_table = 0;
        font->unicode_table_size = 0;
    }
    
    return 0; 
}

static uint32_t psf_next_unicode(psf_font_t *font, size_t *at) {
    const uint8_t *table = (const uint8_t *)font->unicode_table;
    uint32_t value, byte;
    unsigned int length;
    uint32_t minimum;

    if (*at >= font->unicode_table_size) return UINT32_MAX;
    byte = table[(*at)++];
    if (font->version == 1) {
        if (*at >= font->unicode_table_size) return UINT32_MAX;
        value = byte | table[(*at)++] << 8;
        if (value == 0xffff) return UINT32_MAX - 1;
        if (value == 0xfffe) return UINT32_MAX - 2;
        return value;
    }
    if (byte < 0x80) return byte;
    if (byte == 0xff) return UINT32_MAX - 1;
    if (byte == 0xfe) return UINT32_MAX - 2;
    if (byte >= 0xc2 && byte <= 0xdf) {
        minimum = 0x80;
        length = 1;
        value = byte & 31;
    } else if (byte >= 0xe0 && byte <= 0xef) {
        minimum = 0x800;
        length = 2;
        value = byte & 15;
    } else if (byte >= 0xf0 && byte <= 0xf4) {
        minimum = 0x10000;
        length = 3;
        value = byte & 7;
    } else {
        return UINT32_MAX - 3;
    }
    while (length--) {
        if (*at >= font->unicode_table_size || (table[*at] & 0xc0) != 0x80)
            return UINT32_MAX - 3;
        value = (value << 6) | (table[(*at)++] & 63);
    }
    if (value < minimum || (value >= 0xd800 && value <= 0xdfff) || value > 0x10ffff)
        return UINT32_MAX - 3;
    return value;
}

static uint32_t psf_unicode_glyph(psf_font_t *font, uint64_t codepoint,
                                  uint32_t *cache) {
    uint32_t glyph, value, fallback;
    size_t at;
    int sequence;

    glyph = 0;
    at = 0;
    sequence = 0;
    fallback = 0;
    while (glyph < font->numglyph && at < font->unicode_table_size) {
        value = psf_next_unicode(font, &at);
        if (value == UINT32_MAX) break;
        if (value == UINT32_MAX - 1) {
            glyph++;
            sequence = 0;
        } else if (value == UINT32_MAX - 2) {
            sequence = 1;
        } else if (!sequence && value != UINT32_MAX - 3) {
            if (value == codepoint) return glyph;
            if (value == '?') fallback = glyph;
            if (cache && value < 256 && cache[value] == UINT32_MAX) cache[value] = glyph;
        }
    }
    return fallback;
}

static void KERNEL_EARLY_INIT psf_cache_bytes(psf_font_t *font) {
    uint32_t fallback;
    unsigned int i;

    if (!font->unicode_table_size) return;
    font->byte_glyphs = kmalloc(256 * sizeof(*font->byte_glyphs));
    if (!font->byte_glyphs) return;
    for (i = 0; i < 256; i++) font->byte_glyphs[i] = UINT32_MAX;
    fallback = psf_unicode_glyph(font, UINT64_MAX, font->byte_glyphs);
    for (i = 0; i < 256; i++)
        if (font->byte_glyphs[i] == UINT32_MAX) font->byte_glyphs[i] = fallback;
}

int KERNEL_EARLY_INIT psf_load(const void *data, size_t size, psf_font_t *font) {
    const uint8_t *bytes;
    int result;

    if (!data || size < 4 || !font) {
        return -1;
    }
    
    memset(font, 0, sizeof(psf_font_t));
    
    bytes = (const uint8_t *)data;
    KERNEL_INIT_LOG("psf_load: magic=%02X%02X%02X%02X size=%u\n", bytes[0], bytes[1], bytes[2], bytes[3], (unsigned)size);
    
    if (bytes[0] == PSF2_MAGIC0 && bytes[1] == PSF2_MAGIC1 &&
        bytes[2] == PSF2_MAGIC2 && bytes[3] == PSF2_MAGIC3) {
        result = psf2_load(data, size, font);
        if (result == 0) psf_cache_bytes(font);
        if (result == 0) KERNEL_INIT_LOG("psf_load: PSF2 header ok width=%u height=%u glyphs=%u bytes/glyph=%u\n", font->width, font->height, font->numglyph, font->bytesperglyph);
        return result;
    }
    
    if (bytes[0] == PSF1_MAGIC0 && bytes[1] == PSF1_MAGIC1) {
        result = psf1_load(data, size, font);
        if (result == 0) psf_cache_bytes(font);
        if (result == 0) KERNEL_INIT_LOG("psf_load: PSF1 header ok height=%u glyphs=%u\n", font->height, font->numglyph);
        return result;
    }
    
    return -1;
}

const uint8_t *psf_get_glyph(psf_font_t *font, uint64_t codepoint) {
    if (!font || !font->glyphs) {
        return 0;
    }
    
    if (font->byte_glyphs && codepoint < 256) codepoint = font->byte_glyphs[codepoint];
    else if (font->unicode_table_size) codepoint = psf_unicode_glyph(font, codepoint, 0);
    else if (codepoint >= font->numglyph) codepoint = 0;
    return font->glyphs + (codepoint * font->bytesperglyph);
}

void psf_free(psf_font_t *font) {
    if (!font) return;
    kfree(font->byte_glyphs);
    font->byte_glyphs = 0;
    if (!font->owns_data) return;

    if (font->glyphs) {
        kfree(font->glyphs);
        font->glyphs = 0;
    }
    if (font->unicode_table) {
        kfree(font->unicode_table);
        font->unicode_table = 0;
    }
}
