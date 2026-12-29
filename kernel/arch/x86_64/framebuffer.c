#include <lebirun/framebuffer.h>
#include <lebirun/common.h>
#include <lebirun/mem_map.h>
#include <lebirun/smp.h>
#include <lebirun/drivers/fb/bga.h>
#include <lebirun/drivers/fb/vga_modes.h>
#if CONFIG_DRIVER_VIRTIO_VGA || CONFIG_DRIVER_VIRTIO_GPU_PCI
#include <lebirun/drivers/fb/virtio_gpu.h>
#endif
#include <lebirun/console.h>
#include <lebirun/io.h>
#include <lebirun/pit.h>
#include <errno.h>
#include <string.h>

extern uint8_t unifont_glyphs_start[];

static framebuffer_t fb;
static uint64_t cursor_prev_x = 0;
static uint64_t cursor_prev_y = 0;
static char cursor_char = ' ';
static uint32_t cursor_fg = 0xFFFFFFFFu;
static uint32_t cursor_bg = 0;
static int cursor_visible = 1;
static int cursor_drawn = 0;
static int cursor_hidden_by_app = 0;
static int is_tty_mode = 0;
static uint64_t original_fb_width = 0;
static uint64_t original_fb_height = 0;
static uint64_t original_fb_pitch = 0;
static uint64_t original_fb_size = 0;
static uint64_t hw_width = 0;
static uint64_t hw_height = 0;
static uint64_t hw_pitch = 0;
static uint64_t fb_vram_bytes = 0;
static uint64_t mapped_pages_count = 0;
static uint64_t fb_map_flags = VMM_PTE_PRESENT | VMM_PTE_WRITE;

static uint64_t *vram_addr = 0;

static int fb_graphical = 0;
static uint16_t *vga_text_mem = (uint16_t *)(0xB8000 + KERNEL_VMA);
static uint8_t vga_cur_attr = 0x07;

static const uint8_t ansi_to_vga[16] = {
    0, 4, 2, 6, 1, 5, 3, 7,
    8, 12, 10, 14, 9, 13, 11, 15
};

const uint64_t fb_ansi_normal[8] = {
    0xFF000000, 0xFFAA0000, 0xFF00AA00, 0xFFAA5500,
    0xFF0000AA, 0xFFAA00AA, 0xFF00AAAA, 0xFFAAAAAA
};

const uint64_t fb_ansi_intense[8] = {
    0xFF555555, 0xFFFF5555, 0xFF55FF55, 0xFFFFFF55,
    0xFF5555FF, 0xFFFF55FF, 0xFF55FFFF, 0xFFFFFFFF
};

static uint8_t rgb_to_vga_index(uint64_t rgb) {
    int i;
    for (i = 0; i < 8; i++) {
        if (rgb == fb_ansi_normal[i]) return ansi_to_vga[i];
        if (rgb == fb_ansi_intense[i]) return ansi_to_vga[i + 8];
    }
    return 7;
}

static inline unsigned int fb_pixel_bytes(uint8_t bpp) {
    return (bpp + 7u) / 8u;
}

uint32_t fb_palette_color(uint8_t palette_bits, uint8_t index) {
    uint32_t red, green, blue;

    if (palette_bits == 1) return (index & 1u) ? 0xFFFFFFu : 0;
    if (palette_bits == 4)
        return (uint32_t)((index & 8u) ? fb_ansi_intense[index & 7u] : fb_ansi_normal[index & 7u]) & 0xFFFFFFu;
    red = (index >> 5) * 255u / 7u;
    green = ((index >> 2) & 7u) * 255u / 7u;
    blue = (index & 3u) * 85u;
    return (red << 16) | (green << 8) | blue;
}

#if CONFIG_DRIVER_VGA
static void fb_program_palette(uint8_t palette_bits) {
    unsigned int index;
    uint32_t rgb;

    outb(0x3C6, 0xFF);
    outb(0x3C8, 0);
    for (index = 0; index < 256; index++) {
        rgb = fb_palette_color(palette_bits, (uint8_t)index);
        outb(0x3C9, (uint8_t)((rgb >> 18) & 63u));
        outb(0x3C9, (uint8_t)((rgb >> 10) & 63u));
        outb(0x3C9, (uint8_t)((rgb >> 2) & 63u));
    }
}
#endif

static uint32_t fb_encode_color(uint32_t rgb) {
    int r, g, b, dr, dg, db, distance, best_distance;
    unsigned int i, best;
    uint32_t entry;

    if (fb.bpp > 16) return rgb;
    r = (rgb >> 16) & 255u;
    g = (rgb >> 8) & 255u;
    b = rgb & 255u;
    if (fb.bpp == 16) return ((r >> 3) << 11) | ((g >> 2) << 5) | (b >> 3);
    if (fb.bpp == 15) return ((r >> 3) << 10) | ((g >> 3) << 5) | (b >> 3);
    if (fb.palette_bits == 1) return 299 * r + 587 * g + 114 * b >= 128000;
    if (fb.palette_bits != 4) return (r & 224) | ((g >> 3) & 28) | (b >> 6);

    best = 0;
    best_distance = 3 * 256 * 256;
    for (i = 0; i < 16; i++) {
        entry = fb_palette_color(4, (uint8_t)i);
        dr = r - (int)((entry >> 16) & 255u);
        dg = g - (int)((entry >> 8) & 255u);
        db = b - (int)(entry & 255u);
        distance = dr * dr + dg * dg + db * db;
        if (distance < best_distance) {
            best_distance = distance;
            best = i;
        }
    }
    return best;
}

static inline void fb_store_pixel(uint8_t *pixel, unsigned int bytes, uint32_t color) {
    if (bytes == 4) {
        *(uint32_t *)pixel = color;
    } else if (bytes == 3) {
        pixel[0] = (uint8_t)color;
        pixel[1] = (uint8_t)(color >> 8);
        pixel[2] = (uint8_t)(color >> 16);
    } else if (bytes == 2) {
        *(uint16_t *)pixel = (uint16_t)color;
    } else {
        *pixel = (uint8_t)color;
    }
}

static void vga_text_update_cursor(uint64_t x, uint64_t y) {
    uint16_t pos;
    pos = (uint16_t)(y * 80 + x);
    outb(0x3D4, 14);
    outb(0x3D5, (pos >> 8) & 0xFF);
    outb(0x3D4, 15);
    outb(0x3D5, pos & 0xFF);
}

void fb_flush(void) {
#if CONFIG_DRIVER_VIRTIO_VGA || CONFIG_DRIVER_VIRTIO_GPU_PCI
    if (virtio_gpu_is_available()) virtio_gpu_flush();
#endif
}

int fb_avoid_vram_reads(void) {
    if (!fb_graphical) return 1;
    return (fb_map_flags & VMM_PTE_PWT) != 0;
}

#if CONFIG_DRIVER_VGA
static uint64_t decrease_width_step(uint64_t value, uint64_t step) {
    uint64_t delta;
    if (step == 0 || value <= step) {
        return 0;
    }
    delta = value % step;
    if (delta == 0) {
        delta = step;
    }
    if (delta > value) {
        return 0;
    }
    return value - delta;
}

static uint64_t decrease_step(uint64_t value, uint64_t step) {
    uint64_t delta;
    if (step == 0 || value <= step) {
        return 0;
    }
    delta = value % step;
    if (delta == 0) {
        delta = step;
    }
    if (delta > value) {
        return 0;
    }
    return value - delta;
}
#endif

static inline void tlb_flush_page(uint64_t addr) {
    asm volatile("invlpg (%0)" : : "r"(addr) : "memory");
}

static inline void tlb_flush_all(void) {
    uint64_t cr3_val;
    asm volatile("mov %%cr3, %0" : "=r"(cr3_val));
    asm volatile("mov %0, %%cr3" : : "r"(cr3_val) : "memory");
}

static inline void memory_barrier(void) {
    asm volatile("mfence" ::: "memory");
}

static uint64_t screen_buffer_rows = 0;
static uint64_t screen_buffer_cols = 0;
static char *screen_buffer;
static uint32_t *screen_fg_buf;
static uint32_t *screen_bg_buf;

static void fb_fill_u32(uint32_t *ptr, uint32_t value, uint64_t count) {
    uint64_t i;

    for (i = 0; i < count; i++) {
        ptr[i] = value;
    }
}

static void fb_grow_screen_buffer(uint64_t needed_rows, uint64_t needed_cols) {
    uint64_t new_rows;
    uint64_t new_cols;
    uint64_t copy_rows;
    uint64_t copy_cols;
    uint64_t row;
    char *new_buf;
    uint32_t *new_fg;
    uint32_t *new_bg;
    uint64_t old_rows;
    uint64_t old_cols;

    if (needed_rows == 0) needed_rows = 25;
    if (needed_cols == 0) needed_cols = 80;
    if (needed_rows <= screen_buffer_rows && needed_cols <= screen_buffer_cols) return;
    if (needed_rows > SIZE_MAX / needed_cols) return;
    new_rows = needed_rows;
    new_cols = needed_cols;
    if (new_rows < screen_buffer_rows) new_rows = screen_buffer_rows;
    if (new_cols < screen_buffer_cols) new_cols = screen_buffer_cols;
    if (new_rows > SIZE_MAX / new_cols) return;
    old_rows = screen_buffer_rows;
    old_cols = screen_buffer_cols;
    new_buf = (char *)kmalloc(new_rows * new_cols);
    if (!new_buf) return;
    new_fg = NULL;
    new_bg = NULL;
    if (screen_fg_buf || screen_bg_buf) {
        if (new_rows * new_cols > SIZE_MAX / sizeof(uint32_t)) {
            kfree(new_buf);
            return;
        }
        new_fg = (uint32_t *)kmalloc(new_rows * new_cols * sizeof(uint32_t));
        if (!new_fg) { kfree(new_buf); return; }
        new_bg = (uint32_t *)kmalloc(new_rows * new_cols * sizeof(uint32_t));
        if (!new_bg) { kfree(new_buf); kfree(new_fg); return; }
        fb_fill_u32(new_fg, 0xFFFFFFFFu, new_rows * new_cols);
        fb_fill_u32(new_bg, 0, new_rows * new_cols);
    }
    memset(new_buf, ' ', new_rows * new_cols);
    copy_rows = old_rows < new_rows ? old_rows : new_rows;
    copy_cols = old_cols < new_cols ? old_cols : new_cols;
    if (screen_buffer && old_rows > 0) {
        for (row = 0; row < copy_rows; row++)
            memcpy(new_buf + row * new_cols,
                   screen_buffer + row * old_cols, copy_cols);
        kfree(screen_buffer);
    }
    if (screen_fg_buf && old_rows > 0 && new_fg) {
        for (row = 0; row < copy_rows; row++)
            memcpy(new_fg + row * new_cols,
                   screen_fg_buf + row * old_cols,
                   copy_cols * sizeof(uint32_t));
        kfree(screen_fg_buf);
    }
    if (screen_bg_buf && old_rows > 0 && new_bg) {
        for (row = 0; row < copy_rows; row++)
            memcpy(new_bg + row * new_cols,
                   screen_bg_buf + row * old_cols,
                   copy_cols * sizeof(uint32_t));
        kfree(screen_bg_buf);
    }
    screen_buffer = new_buf;
    screen_fg_buf = new_fg;
    screen_bg_buf = new_bg;
    screen_buffer_rows = new_rows;
    screen_buffer_cols = new_cols;
}

static int fb_ensure_color_buffers(void) {
    uint32_t *new_fg;
    uint32_t *new_bg;
    uint64_t cells;

    if (screen_fg_buf && screen_bg_buf) return 1;
    if (screen_buffer_rows == 0 || screen_buffer_cols == 0) return 0;
    if (screen_buffer_rows > SIZE_MAX / screen_buffer_cols) return 0;
    cells = screen_buffer_rows * screen_buffer_cols;
    if (cells > SIZE_MAX / sizeof(uint32_t)) return 0;
    new_fg = (uint32_t *)kmalloc(cells * sizeof(uint32_t));
    if (!new_fg) return 0;
    new_bg = (uint32_t *)kmalloc(cells * sizeof(uint32_t));
    if (!new_bg) {
        kfree(new_fg);
        return 0;
    }
    fb_fill_u32(new_fg, 0xFFFFFFFFu, cells);
    fb_fill_u32(new_bg, 0, cells);
    screen_fg_buf = new_fg;
    screen_bg_buf = new_bg;
    return 1;
}

void fb_reclaim_unused(void) {
    if (!console_is_initialized()) return;
    if (screen_buffer) {
        kfree(screen_buffer);
        screen_buffer = NULL;
    }
    if (screen_fg_buf) {
        kfree(screen_fg_buf);
        screen_fg_buf = NULL;
    }
    if (screen_bg_buf) {
        kfree(screen_bg_buf);
        screen_bg_buf = NULL;
    }
    screen_buffer_rows = 0;
    screen_buffer_cols = 0;
}

static void fb_render_cursor_rows(uint64_t cx, uint64_t cy, int underline) {
    const uint8_t *glyph;
    uint64_t px;
    uint64_t py;
    uint64_t row;
    uint64_t col;
    uint64_t bytes_per_pixel;
    uint64_t bytes_per_line;
    uint64_t byte_idx;
    uint8_t bit;
    uint32_t fg, bg, color;
    uint8_t *pixel;

    if (!fb.font || !fb.font->glyphs) return;
    glyph = psf_get_glyph(fb.font, (uint8_t)cursor_char);
    if (!glyph) return;
    bytes_per_pixel = fb_pixel_bytes(fb.bpp);
    if (bytes_per_pixel == 0) return;
    bytes_per_line = fb.font->bytesperglyph / fb.font->height;
    if (bytes_per_line == 0) bytes_per_line = (fb.font->width + 7) / 8;
    px = cx * fb.font->width;
    py = cy * fb.font->height + fb.font->height - 2;
    fg = fb_encode_color(cursor_fg);
    bg = fb_encode_color(cursor_bg);
    if (fb.palette_bits == 1 && fg == bg && ((cursor_fg ^ cursor_bg) & 0xFFFFFFu)) fg ^= 1u;
    for (row = 0; row < 2; row++) {
        for (col = 0; col < fb.font->width; col++) {
            if (px + col >= hw_width || py + row >= hw_height) continue;
            byte_idx = (fb.font->height - 2 + row) * bytes_per_line + col / 8;
            bit = 7 - (col % 8);
            color = underline || (glyph[byte_idx] & (1u << bit)) ? fg : bg;
            pixel = (uint8_t *)fb.addr + (py + row) * hw_pitch +
                    (px + col) * bytes_per_pixel;
            fb_store_pixel(pixel, bytes_per_pixel, color);
        }
    }
#if CONFIG_DRIVER_VIRTIO_VGA || CONFIG_DRIVER_VIRTIO_GPU_PCI
    virtio_gpu_mark_dirty(px, py, fb.font->width, 2);
#endif
}

static const uint8_t default_font_data[] KERNEL_INIT_RODATA = {
    0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,
    0x00,0x00,0x7E,0x81,0xA5,0x81,0x81,0xBD,0x99,0x81,0x81,0x7E,0x00,0x00,0x00,0x00,
    0x00,0x00,0x7E,0xFF,0xDB,0xFF,0xFF,0xC3,0xE7,0xFF,0xFF,0x7E,0x00,0x00,0x00,0x00,
    0x00,0x00,0x00,0x00,0x6C,0xFE,0xFE,0xFE,0xFE,0x7C,0x38,0x10,0x00,0x00,0x00,0x00,
    0x00,0x00,0x00,0x00,0x10,0x38,0x7C,0xFE,0x7C,0x38,0x10,0x00,0x00,0x00,0x00,0x00,
    0x00,0x00,0x00,0x18,0x3C,0x3C,0xE7,0xE7,0xE7,0x18,0x18,0x3C,0x00,0x00,0x00,0x00,
    0x00,0x00,0x00,0x18,0x3C,0x7E,0xFF,0xFF,0x7E,0x18,0x18,0x3C,0x00,0x00,0x00,0x00,
    0x00,0x00,0x00,0x00,0x00,0x00,0x18,0x3C,0x3C,0x18,0x00,0x00,0x00,0x00,0x00,0x00,
    0xFF,0xFF,0xFF,0xFF,0xFF,0xFF,0xE7,0xC3,0xC3,0xE7,0xFF,0xFF,0xFF,0xFF,0xFF,0xFF,
    0x00,0x00,0x00,0x00,0x00,0x3C,0x66,0x42,0x42,0x66,0x3C,0x00,0x00,0x00,0x00,0x00,
    0xFF,0xFF,0xFF,0xFF,0xFF,0xC3,0x99,0xBD,0xBD,0x99,0xC3,0xFF,0xFF,0xFF,0xFF,0xFF,
    0x00,0x00,0x1E,0x0E,0x1A,0x32,0x78,0xCC,0xCC,0xCC,0xCC,0x78,0x00,0x00,0x00,0x00,
    0x00,0x00,0x3C,0x66,0x66,0x66,0x66,0x3C,0x18,0x7E,0x18,0x18,0x00,0x00,0x00,0x00,
    0x00,0x00,0x3F,0x33,0x3F,0x30,0x30,0x30,0x30,0x70,0xF0,0xE0,0x00,0x00,0x00,0x00,
    0x00,0x00,0x7F,0x63,0x7F,0x63,0x63,0x63,0x63,0x67,0xE7,0xE6,0xC0,0x00,0x00,0x00,
    0x00,0x00,0x00,0x18,0x18,0xDB,0x3C,0xE7,0x3C,0xDB,0x18,0x18,0x00,0x00,0x00,0x00,
    0x00,0x80,0xC0,0xE0,0xF0,0xF8,0xFE,0xF8,0xF0,0xE0,0xC0,0x80,0x00,0x00,0x00,0x00,
    0x00,0x02,0x06,0x0E,0x1E,0x3E,0xFE,0x3E,0x1E,0x0E,0x06,0x02,0x00,0x00,0x00,0x00,
    0x00,0x00,0x18,0x3C,0x7E,0x18,0x18,0x18,0x7E,0x3C,0x18,0x00,0x00,0x00,0x00,0x00,
    0x00,0x00,0x66,0x66,0x66,0x66,0x66,0x66,0x66,0x00,0x66,0x66,0x00,0x00,0x00,0x00,
    0x00,0x00,0x7F,0xDB,0xDB,0xDB,0x7B,0x1B,0x1B,0x1B,0x1B,0x1B,0x00,0x00,0x00,0x00,
    0x00,0x7C,0xC6,0x60,0x38,0x6C,0xC6,0xC6,0x6C,0x38,0x0C,0xC6,0x7C,0x00,0x00,0x00,
    0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0xFE,0xFE,0xFE,0xFE,0x00,0x00,0x00,0x00,
    0x00,0x00,0x18,0x3C,0x7E,0x18,0x18,0x18,0x7E,0x3C,0x18,0x7E,0x00,0x00,0x00,0x00,
    0x00,0x00,0x18,0x3C,0x7E,0x18,0x18,0x18,0x18,0x18,0x18,0x18,0x00,0x00,0x00,0x00,
    0x00,0x00,0x18,0x18,0x18,0x18,0x18,0x18,0x18,0x7E,0x3C,0x18,0x00,0x00,0x00,0x00,
    0x00,0x00,0x00,0x00,0x00,0x18,0x0C,0xFE,0x0C,0x18,0x00,0x00,0x00,0x00,0x00,0x00,
    0x00,0x00,0x00,0x00,0x00,0x30,0x60,0xFE,0x60,0x30,0x00,0x00,0x00,0x00,0x00,0x00,
    0x00,0x00,0x00,0x00,0x00,0x00,0xC0,0xC0,0xC0,0xFE,0x00,0x00,0x00,0x00,0x00,0x00,
    0x00,0x00,0x00,0x00,0x00,0x24,0x66,0xFF,0x66,0x24,0x00,0x00,0x00,0x00,0x00,0x00,
    0x00,0x00,0x00,0x00,0x10,0x38,0x38,0x7C,0x7C,0xFE,0xFE,0x00,0x00,0x00,0x00,0x00,
    0x00,0x00,0x00,0x00,0xFE,0xFE,0x7C,0x7C,0x38,0x38,0x10,0x00,0x00,0x00,0x00,0x00,
    0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,
    0x00,0x00,0x18,0x3C,0x3C,0x3C,0x18,0x18,0x18,0x00,0x18,0x18,0x00,0x00,0x00,0x00,
    0x00,0x66,0x66,0x66,0x24,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,
    0x00,0x00,0x00,0x6C,0x6C,0xFE,0x6C,0x6C,0x6C,0xFE,0x6C,0x6C,0x00,0x00,0x00,0x00,
    0x18,0x18,0x7C,0xC6,0xC2,0xC0,0x7C,0x06,0x06,0x86,0xC6,0x7C,0x18,0x18,0x00,0x00,
    0x00,0x00,0x00,0x00,0xC2,0xC6,0x0C,0x18,0x30,0x60,0xC6,0x86,0x00,0x00,0x00,0x00,
    0x00,0x00,0x38,0x6C,0x6C,0x38,0x76,0xDC,0xCC,0xCC,0xCC,0x76,0x00,0x00,0x00,0x00,
    0x00,0x30,0x30,0x30,0x60,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,
    0x00,0x00,0x0C,0x18,0x30,0x30,0x30,0x30,0x30,0x30,0x18,0x0C,0x00,0x00,0x00,0x00,
    0x00,0x00,0x30,0x18,0x0C,0x0C,0x0C,0x0C,0x0C,0x0C,0x18,0x30,0x00,0x00,0x00,0x00,
    0x00,0x00,0x00,0x00,0x00,0x66,0x3C,0xFF,0x3C,0x66,0x00,0x00,0x00,0x00,0x00,0x00,
    0x00,0x00,0x00,0x00,0x00,0x18,0x18,0x7E,0x18,0x18,0x00,0x00,0x00,0x00,0x00,0x00,
    0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x18,0x18,0x18,0x30,0x00,0x00,0x00,
    0x00,0x00,0x00,0x00,0x00,0x00,0x00,0xFE,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,
    0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x18,0x18,0x00,0x00,0x00,0x00,
    0x00,0x00,0x00,0x00,0x02,0x06,0x0C,0x18,0x30,0x60,0xC0,0x80,0x00,0x00,0x00,0x00,
    0x00,0x00,0x3C,0x66,0xC3,0xC3,0xDB,0xDB,0xC3,0xC3,0x66,0x3C,0x00,0x00,0x00,0x00,
    0x00,0x00,0x18,0x38,0x78,0x18,0x18,0x18,0x18,0x18,0x18,0x7E,0x00,0x00,0x00,0x00,
    0x00,0x00,0x7C,0xC6,0x06,0x0C,0x18,0x30,0x60,0xC0,0xC6,0xFE,0x00,0x00,0x00,0x00,
    0x00,0x00,0x7C,0xC6,0x06,0x06,0x3C,0x06,0x06,0x06,0xC6,0x7C,0x00,0x00,0x00,0x00,
    0x00,0x00,0x0C,0x1C,0x3C,0x6C,0xCC,0xFE,0x0C,0x0C,0x0C,0x1E,0x00,0x00,0x00,0x00,
    0x00,0x00,0xFE,0xC0,0xC0,0xC0,0xFC,0x06,0x06,0x06,0xC6,0x7C,0x00,0x00,0x00,0x00,
    0x00,0x00,0x38,0x60,0xC0,0xC0,0xFC,0xC6,0xC6,0xC6,0xC6,0x7C,0x00,0x00,0x00,0x00,
    0x00,0x00,0xFE,0xC6,0x06,0x06,0x0C,0x18,0x30,0x30,0x30,0x30,0x00,0x00,0x00,0x00,
    0x00,0x00,0x7C,0xC6,0xC6,0xC6,0x7C,0xC6,0xC6,0xC6,0xC6,0x7C,0x00,0x00,0x00,0x00,
    0x00,0x00,0x7C,0xC6,0xC6,0xC6,0x7E,0x06,0x06,0x06,0x0C,0x78,0x00,0x00,0x00,0x00,
    0x00,0x00,0x00,0x00,0x18,0x18,0x00,0x00,0x00,0x18,0x18,0x00,0x00,0x00,0x00,0x00,
    0x00,0x00,0x00,0x00,0x18,0x18,0x00,0x00,0x00,0x18,0x18,0x30,0x00,0x00,0x00,0x00,
    0x00,0x00,0x00,0x06,0x0C,0x18,0x30,0x60,0x30,0x18,0x0C,0x06,0x00,0x00,0x00,0x00,
    0x00,0x00,0x00,0x00,0x00,0x7E,0x00,0x00,0x7E,0x00,0x00,0x00,0x00,0x00,0x00,0x00,
    0x00,0x00,0x00,0x60,0x30,0x18,0x0C,0x06,0x0C,0x18,0x30,0x60,0x00,0x00,0x00,0x00,
    0x00,0x00,0x7C,0xC6,0xC6,0x0C,0x18,0x18,0x18,0x00,0x18,0x18,0x00,0x00,0x00,0x00,
    0x00,0x00,0x00,0x7C,0xC6,0xC6,0xDE,0xDE,0xDE,0xDC,0xC0,0x7C,0x00,0x00,0x00,0x00,
    0x00,0x00,0x10,0x38,0x6C,0xC6,0xC6,0xFE,0xC6,0xC6,0xC6,0xC6,0x00,0x00,0x00,0x00,
    0x00,0x00,0xFC,0x66,0x66,0x66,0x7C,0x66,0x66,0x66,0x66,0xFC,0x00,0x00,0x00,0x00,
    0x00,0x00,0x3C,0x66,0xC2,0xC0,0xC0,0xC0,0xC0,0xC2,0x66,0x3C,0x00,0x00,0x00,0x00,
    0x00,0x00,0xF8,0x6C,0x66,0x66,0x66,0x66,0x66,0x66,0x6C,0xF8,0x00,0x00,0x00,0x00,
    0x00,0x00,0xFE,0x66,0x62,0x68,0x78,0x68,0x60,0x62,0x66,0xFE,0x00,0x00,0x00,0x00,
    0x00,0x00,0xFE,0x66,0x62,0x68,0x78,0x68,0x60,0x60,0x60,0xF0,0x00,0x00,0x00,0x00,
    0x00,0x00,0x3C,0x66,0xC2,0xC0,0xC0,0xDE,0xC6,0xC6,0x66,0x3A,0x00,0x00,0x00,0x00,
    0x00,0x00,0xC6,0xC6,0xC6,0xC6,0xFE,0xC6,0xC6,0xC6,0xC6,0xC6,0x00,0x00,0x00,0x00,
    0x00,0x00,0x3C,0x18,0x18,0x18,0x18,0x18,0x18,0x18,0x18,0x3C,0x00,0x00,0x00,0x00,
    0x00,0x00,0x1E,0x0C,0x0C,0x0C,0x0C,0x0C,0xCC,0xCC,0xCC,0x78,0x00,0x00,0x00,0x00,
    0x00,0x00,0xE6,0x66,0x66,0x6C,0x78,0x78,0x6C,0x66,0x66,0xE6,0x00,0x00,0x00,0x00,
    0x00,0x00,0xF0,0x60,0x60,0x60,0x60,0x60,0x60,0x62,0x66,0xFE,0x00,0x00,0x00,0x00,
    0x00,0x00,0xC3,0xE7,0xFF,0xFF,0xDB,0xC3,0xC3,0xC3,0xC3,0xC3,0x00,0x00,0x00,0x00,
    0x00,0x00,0xC6,0xE6,0xF6,0xFE,0xDE,0xCE,0xC6,0xC6,0xC6,0xC6,0x00,0x00,0x00,0x00,
    0x00,0x00,0x7C,0xC6,0xC6,0xC6,0xC6,0xC6,0xC6,0xC6,0xC6,0x7C,0x00,0x00,0x00,0x00,
    0x00,0x00,0xFC,0x66,0x66,0x66,0x7C,0x60,0x60,0x60,0x60,0xF0,0x00,0x00,0x00,0x00,
    0x00,0x00,0x7C,0xC6,0xC6,0xC6,0xC6,0xC6,0xC6,0xD6,0xDE,0x7C,0x0C,0x0E,0x00,0x00,
    0x00,0x00,0xFC,0x66,0x66,0x66,0x7C,0x6C,0x66,0x66,0x66,0xE6,0x00,0x00,0x00,0x00,
    0x00,0x00,0x7C,0xC6,0xC6,0x60,0x38,0x0C,0x06,0xC6,0xC6,0x7C,0x00,0x00,0x00,0x00,
    0x00,0x00,0xFF,0xDB,0x99,0x18,0x18,0x18,0x18,0x18,0x18,0x3C,0x00,0x00,0x00,0x00,
    0x00,0x00,0xC6,0xC6,0xC6,0xC6,0xC6,0xC6,0xC6,0xC6,0xC6,0x7C,0x00,0x00,0x00,0x00,
    0x00,0x00,0xC3,0xC3,0xC3,0xC3,0xC3,0xC3,0xC3,0x66,0x3C,0x18,0x00,0x00,0x00,0x00,
    0x00,0x00,0xC3,0xC3,0xC3,0xC3,0xC3,0xDB,0xDB,0xFF,0x66,0x66,0x00,0x00,0x00,0x00,
    0x00,0x00,0xC3,0xC3,0x66,0x3C,0x18,0x18,0x3C,0x66,0xC3,0xC3,0x00,0x00,0x00,0x00,
    0x00,0x00,0xC3,0xC3,0xC3,0x66,0x3C,0x18,0x18,0x18,0x18,0x3C,0x00,0x00,0x00,0x00,
    0x00,0x00,0xFF,0xC3,0x86,0x0C,0x18,0x30,0x60,0xC1,0xC3,0xFF,0x00,0x00,0x00,0x00,
    0x00,0x00,0x3C,0x30,0x30,0x30,0x30,0x30,0x30,0x30,0x30,0x3C,0x00,0x00,0x00,0x00,
    0x00,0x00,0x00,0x80,0xC0,0xE0,0x70,0x38,0x1C,0x0E,0x06,0x02,0x00,0x00,0x00,0x00,
    0x00,0x00,0x3C,0x0C,0x0C,0x0C,0x0C,0x0C,0x0C,0x0C,0x0C,0x3C,0x00,0x00,0x00,0x00,
    0x10,0x38,0x6C,0xC6,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,
    0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0xFF,0x00,0x00,
    0x30,0x30,0x18,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,
    0x00,0x00,0x00,0x00,0x00,0x78,0x0C,0x7C,0xCC,0xCC,0xCC,0x76,0x00,0x00,0x00,0x00,
    0x00,0x00,0xE0,0x60,0x60,0x78,0x6C,0x66,0x66,0x66,0x66,0x7C,0x00,0x00,0x00,0x00,
    0x00,0x00,0x00,0x00,0x00,0x7C,0xC6,0xC0,0xC0,0xC0,0xC6,0x7C,0x00,0x00,0x00,0x00,
    0x00,0x00,0x1C,0x0C,0x0C,0x3C,0x6C,0xCC,0xCC,0xCC,0xCC,0x76,0x00,0x00,0x00,0x00,
    0x00,0x00,0x00,0x00,0x00,0x7C,0xC6,0xFE,0xC0,0xC0,0xC6,0x7C,0x00,0x00,0x00,0x00,
    0x00,0x00,0x38,0x6C,0x64,0x60,0xF0,0x60,0x60,0x60,0x60,0xF0,0x00,0x00,0x00,0x00,
    0x00,0x00,0x00,0x00,0x00,0x76,0xCC,0xCC,0xCC,0xCC,0xCC,0x7C,0x0C,0xCC,0x78,0x00,
    0x00,0x00,0xE0,0x60,0x60,0x6C,0x76,0x66,0x66,0x66,0x66,0xE6,0x00,0x00,0x00,0x00,
    0x00,0x00,0x18,0x18,0x00,0x38,0x18,0x18,0x18,0x18,0x18,0x3C,0x00,0x00,0x00,0x00,
    0x00,0x00,0x06,0x06,0x00,0x0E,0x06,0x06,0x06,0x06,0x06,0x06,0x66,0x66,0x3C,0x00,
    0x00,0x00,0xE0,0x60,0x60,0x66,0x6C,0x78,0x78,0x6C,0x66,0xE6,0x00,0x00,0x00,0x00,
    0x00,0x00,0x38,0x18,0x18,0x18,0x18,0x18,0x18,0x18,0x18,0x3C,0x00,0x00,0x00,0x00,
    0x00,0x00,0x00,0x00,0x00,0xE6,0xFF,0xDB,0xDB,0xDB,0xDB,0xDB,0x00,0x00,0x00,0x00,
    0x00,0x00,0x00,0x00,0x00,0xDC,0x66,0x66,0x66,0x66,0x66,0x66,0x00,0x00,0x00,0x00,
    0x00,0x00,0x00,0x00,0x00,0x7C,0xC6,0xC6,0xC6,0xC6,0xC6,0x7C,0x00,0x00,0x00,0x00,
    0x00,0x00,0x00,0x00,0x00,0xDC,0x66,0x66,0x66,0x66,0x66,0x7C,0x60,0x60,0xF0,0x00,
    0x00,0x00,0x00,0x00,0x00,0x76,0xCC,0xCC,0xCC,0xCC,0xCC,0x7C,0x0C,0x0C,0x1E,0x00,
    0x00,0x00,0x00,0x00,0x00,0xDC,0x76,0x66,0x60,0x60,0x60,0xF0,0x00,0x00,0x00,0x00,
    0x00,0x00,0x00,0x00,0x00,0x7C,0xC6,0x60,0x38,0x0C,0xC6,0x7C,0x00,0x00,0x00,0x00,
    0x00,0x00,0x10,0x30,0x30,0xFC,0x30,0x30,0x30,0x30,0x36,0x1C,0x00,0x00,0x00,0x00,
    0x00,0x00,0x00,0x00,0x00,0xCC,0xCC,0xCC,0xCC,0xCC,0xCC,0x76,0x00,0x00,0x00,0x00,
    0x00,0x00,0x00,0x00,0x00,0xC3,0xC3,0xC3,0xC3,0x66,0x3C,0x18,0x00,0x00,0x00,0x00,
    0x00,0x00,0x00,0x00,0x00,0xC3,0xC3,0xC3,0xDB,0xDB,0xFF,0x66,0x00,0x00,0x00,0x00,
    0x00,0x00,0x00,0x00,0x00,0xC3,0x66,0x3C,0x18,0x3C,0x66,0xC3,0x00,0x00,0x00,0x00,
    0x00,0x00,0x00,0x00,0x00,0xC6,0xC6,0xC6,0xC6,0xC6,0xC6,0x7E,0x06,0x0C,0xF8,0x00,
    0x00,0x00,0x00,0x00,0x00,0xFE,0xCC,0x18,0x30,0x60,0xC6,0xFE,0x00,0x00,0x00,0x00,
    0x00,0x00,0x0E,0x18,0x18,0x18,0x70,0x18,0x18,0x18,0x18,0x0E,0x00,0x00,0x00,0x00,
    0x00,0x00,0x18,0x18,0x18,0x18,0x00,0x18,0x18,0x18,0x18,0x18,0x00,0x00,0x00,0x00,
    0x00,0x00,0x70,0x18,0x18,0x18,0x0E,0x18,0x18,0x18,0x18,0x70,0x00,0x00,0x00,0x00,
    0x00,0x00,0x76,0xDC,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,
    0x00,0x00,0x00,0x00,0x10,0x38,0x6C,0xC6,0xC6,0xC6,0xFE,0x00,0x00,0x00,0x00,0x00,
};

static psf_font_t default_font = {
    .version = 1,
    .width = 8,
    .height = 16,
    .bytesperglyph = 16,
    .numglyph = 256,
    .glyphs = unifont_glyphs_start,
    .unicode_table = 0,
    .unicode_table_size = 0
};

const uint8_t *KERNEL_INIT fb_get_default_font_data(void) {
    return default_font_data;
}

static void fb_clear_region(uint64_t start_y, uint64_t end_y) {
    unsigned int bytes_per_pixel;
    uint64_t line_bytes, y, x;
    uint8_t *row;
    uint32_t color;

    bytes_per_pixel = fb_pixel_bytes(fb.bpp);
    if (!bytes_per_pixel) return;
    if (end_y > hw_height) end_y = hw_height;
    if (start_y >= end_y) return;

    line_bytes = hw_width * bytes_per_pixel;
    if (line_bytes > hw_pitch) line_bytes = hw_pitch;
    color = fb_encode_color((uint32_t)fb.bg_color);
    for (y = start_y; y < end_y; y++) {
        row = (uint8_t *)fb.addr + y * hw_pitch;
        if (!color || bytes_per_pixel == 1) {
            memset(row, (uint8_t)color, line_bytes);
        } else {
            for (x = 0; x + bytes_per_pixel <= line_bytes; x += bytes_per_pixel)
                fb_store_pixel(row + x, bytes_per_pixel, color);
        }
    }
#if CONFIG_DRIVER_VIRTIO_VGA || CONFIG_DRIVER_VIRTIO_GPU_PCI
    virtio_gpu_mark_dirty(0, start_y, hw_width, end_y - start_y);
#endif
}

#if CONFIG_DRIVER_VIRTIO_VGA || CONFIG_DRIVER_VIRTIO_GPU_PCI
#define FB_INIT_SECTION
#else
#define FB_INIT_SECTION KERNEL_INIT
#endif

void FB_INIT_SECTION fb_detect_vram(void) {
    uint64_t vram;

    vram = original_fb_size;
#if CONFIG_DRIVER_VGA
    if (original_fb_size) {
        if (bga_is_available()) vram = bga_get_vram_bytes();
        else if (vga_is_cirrus()) vram = vga_get_vram_bytes();
    }
#endif
    fb_vram_bytes = vram > original_fb_size ? vram : original_fb_size;
}

int FB_INIT_SECTION fb_init(uint64_t addr, uint64_t width, uint64_t height,
                            uint64_t pitch, uint8_t bpp, uint8_t type) {
    uint64_t fb_phys;
    uint64_t fb_size;
    uint64_t num_pages;
    uint64_t phys;
    uint64_t virt;
    uint64_t mapped_size;
    uint64_t remaining;
    uint64_t step;
    uint64_t bytes_per_pixel;
    uint64_t map_flags;
    int initial_mapping;

    initial_mapping = mapped_pages_count == 0;
    map_flags = VMM_PTE_PRESENT | VMM_PTE_WRITE;
#if CONFIG_DRIVER_VIRTIO_VGA || CONFIG_DRIVER_VIRTIO_GPU_PCI
    if (!virtio_gpu_is_available()) map_flags |= VMM_PTE_PWT;
#else
    map_flags |= VMM_PTE_PWT;
#endif
    fb_map_flags = map_flags;
    fb_phys = (uint64_t)addr;
    if (height != 0 && pitch > UINT64_MAX / height) return -1;
    fb_size = pitch * height;
    if (fb_size > UINT64_MAX - fb_phys) return -1;
    if (fb_size > UINT64_MAX - (KERNEL_VMA + 0x20000000ULL)) return -1;

    fb.width = width;
    fb.height = height;
    fb.pitch = pitch;
    fb.bpp = bpp;
    fb.type = type;
    fb.palette_bits = 0;
    fb.phys_addr = addr;
    fb.refresh_rate = 60;
    
    num_pages = 0;
    mapped_size = 0;

    while (mapped_size < fb_size) {
        phys = fb_phys + mapped_size;
        virt = (KERNEL_VMA + 0x20000000ULL) + mapped_size;
        remaining = fb_size - mapped_size;
        if (initial_mapping && remaining >= VMM_HUGE_PAGE_SIZE &&
            ((phys | virt) & (VMM_HUGE_PAGE_SIZE - 1)) == 0 &&
            vmm_map_huge_page(virt, phys, map_flags) == 0) {
            mapped_size += VMM_HUGE_PAGE_SIZE;
            num_pages += VMM_HUGE_PAGE_SIZE / PAGE_SIZE;
        } else {
            vmm_map_page(virt, phys, map_flags);
            step = remaining;
            if (step > PAGE_SIZE) step = PAGE_SIZE;
            mapped_size += step;
            num_pages++;
        }
    }
    mapped_pages_count = num_pages;
    
    tlb_flush_all();
    smp_tlb_flush_all_sync();
    memory_barrier();
    
    vram_addr = (uint64_t *)(KERNEL_VMA + 0x20000000ULL);
    fb.addr = vram_addr;

    if (!fb.font || !fb.font->glyphs) fb.font = &default_font;
    fb.fg_color = 0xFFFFFFFF;
    fb.bg_color = 0x00000000;
    fb.cursor_x = 0;
    fb.cursor_y = 0;
    fb.cols = width / fb.font->width;
    fb.rows = height / fb.font->height;
    original_fb_width = width;
    original_fb_height = height;
    original_fb_pitch = pitch;
    original_fb_size = fb_size;
    if (console_is_initialized()) fb_detect_vram();
    hw_height = height;
    hw_pitch = pitch;
    bytes_per_pixel = fb_pixel_bytes(bpp);
    hw_width = bytes_per_pixel ? (pitch / bytes_per_pixel) : width;
    
    is_tty_mode = (type == 0);
    
    if (!console_is_initialized() || screen_buffer)
        fb_grow_screen_buffer(fb.rows, fb.cols);

    fb_graphical = 1;
    fb_clear();
    return 0;
}

#undef FB_INIT_SECTION

int KERNEL_INIT fb_boot_graphical(uint32_t req_w, uint32_t req_h) {
#if CONFIG_DRIVER_VGA
    uint64_t lfb;
    uint64_t pitch;
    uint64_t vram;
    uint64_t need;

    if (req_w == 0 || req_h == 0 || req_w > 16384 || req_h > 16384) return -1;
    if (bga_is_available()) {
        lfb = bga_get_lfb_base();
        vram = bga_get_vram_bytes();
        if (lfb && vram &&
            bga_set_mode((uint16_t)req_w, (uint16_t)req_h, 32, &pitch) == 0) {
            need = pitch * (uint64_t)req_h;
            if (pitch >= (uint64_t)req_w * 4u && need <= vram &&
                fb_init(lfb, req_w, req_h, pitch, 32, 1) == 0) return 0;
        }
        return -1;
    }
    if (vga_is_cirrus()) {
        lfb = vga_get_framebuffer_base();
        vram = vga_get_vram_bytes();
        if (lfb && vram &&
            vga_set_mode((uint16_t)req_w, (uint16_t)req_h, 32, &pitch) == 0) {
            need = pitch * (uint64_t)req_h;
            if (pitch >= (uint64_t)req_w * 4u && need <= vram &&
                fb_init(lfb, req_w, req_h, pitch, 32, 1) == 0) return 0;
        }
        return -1;
    }
#else
    (void)req_w;
    (void)req_h;
#endif
    return -1;
}

int KERNEL_INIT fb_remodeset_grub(uint32_t *width, uint32_t *height, uint32_t *pitch, uint8_t *bpp, uint32_t req_w, uint32_t req_h) {
#if CONFIG_DRIVER_VGA
    uint64_t new_pitch;
    uint64_t vram;
    uint64_t need;

    if (!width || !height || !pitch || !bpp) return -1;
    if (!bga_is_available()) return -1;
    if (req_w == 0 || req_h == 0 || req_w > 16384 || req_h > 16384) return -1;
    if (*width == req_w && *height == req_h && *bpp == 32) return -1;
    vram = bga_get_vram_bytes();
    if (!vram) return -1;
    if (bga_set_mode((uint16_t)req_w, (uint16_t)req_h, 32, &new_pitch) != 0) return -1;
    if (!new_pitch || new_pitch < (uint64_t)req_w * 4u) return -1;
    if (new_pitch > UINT64_MAX / (uint64_t)req_h) return -1;
    need = new_pitch * (uint64_t)req_h;
    if (need > vram) return -1;
    *width = req_w;
    *height = req_h;
    *pitch = (uint32_t)new_pitch;
    *bpp = 32;
    return 0;
#else
    (void)width;
    (void)height;
    (void)pitch;
    (void)bpp;
    (void)req_w;
    (void)req_h;
    return -1;
#endif
}

void KERNEL_EARLY_INIT fb_init_textmode(const uint8_t *font_glyphs, uint16_t num_chars, uint8_t font_height) {
    if (font_height == 0) font_height = 16;
#if CONFIG_DRIVER_VGA
    __asm__ volatile("outw %0, %1" : : "a"((uint16_t)4), "Nd"((uint16_t)0x01CE));
    __asm__ volatile("outw %0, %1" : : "a"((uint16_t)0), "Nd"((uint16_t)0x01CF));
    vga_set_text_mode(font_glyphs, num_chars, font_height);
#else
    (void)font_glyphs;
    (void)num_chars;
#endif

    fb.rows = 25;
    fb.cols = 80;
    fb.font = NULL;
    fb.addr = NULL;
    fb_graphical = 0;
    fb.cursor_x = 0;
    fb.cursor_y = 0;
}

void KERNEL_INIT fb_set_font(psf_font_t *font) {
    uint64_t old_cols;
    uint64_t old_rows;
    uint64_t redraw_rows;
    uint64_t redraw_cols;
    uint64_t r;
    uint64_t c;
    uint64_t clear_height;
    uint64_t bytes_per_pixel;

    if (font && font->glyphs) {
        old_cols = fb.cols;
        old_rows = fb.rows;
        fb.font = font;
        if (!font->width || !font->height) {
            fb.cols = 0;
            fb.rows = 0;
        } else {
            fb.cols = fb.width / font->width;
            fb.rows = fb.height / font->height;
        }
        if ((!console_is_initialized() || screen_buffer) &&
            (fb.cols > screen_buffer_cols || fb.rows > screen_buffer_rows))
            fb_grow_screen_buffer(fb.rows, fb.cols);
        if (fb.cursor_x >= fb.cols && fb.cols) fb.cursor_x = fb.cols - 1;
        if (fb.cursor_y >= fb.rows && fb.rows) fb.cursor_y = fb.rows - 1;

        if (console_is_initialized()) {
            if (old_cols != fb.cols) {
                console_rewrap_all(old_cols, fb.cols, fb.rows);
            }
            console_clamp_cursors(fb.cols, fb.rows);
            if (fb_graphical) {
                clear_height = (fb.height < hw_height) ? fb.height : hw_height;
                if (clear_height > 0) fb_clear_region(0, clear_height);
            }
            console_force_redraw();
        } else if (screen_buffer && screen_buffer_rows > 0 && fb.cols > 0 && fb.rows > 0 && fb_graphical) {
            bytes_per_pixel = fb_pixel_bytes(fb.bpp);
            clear_height = (fb.height < hw_height) ? fb.height : hw_height;
            if (clear_height > 0 && bytes_per_pixel > 0) fb_clear_region(0, clear_height);
            redraw_rows = fb.rows;
            if (redraw_rows > screen_buffer_rows) redraw_rows = screen_buffer_rows;
            if (redraw_rows > old_rows && old_rows > 0) redraw_rows = old_rows;
            redraw_cols = fb.cols;
            if (redraw_cols > old_cols && old_cols > 0) redraw_cols = old_cols;
            for (r = 0; r < redraw_rows; r++) {
                for (c = 0; c < redraw_cols; c++) {
                    if (c < screen_buffer_cols &&
                        (unsigned char)screen_buffer[r * screen_buffer_cols + c] >= 32) {
                        fb_putchar(screen_buffer[r * screen_buffer_cols + c], c, r);
                    }
                }
            }
        } else {
            fb_clear();
        }

        cursor_drawn = 0;
        cursor_prev_x = fb.cursor_x;
        cursor_prev_y = fb.cursor_y;
    }
}

void fb_set_colors(uint64_t fg, uint64_t bg) {
    uint8_t vga_fg;
    uint8_t vga_bg;

    fb.fg_color = fg;
    fb.bg_color = bg;
    if (!fb_graphical) {
        vga_fg = rgb_to_vga_index(fg);
        vga_bg = rgb_to_vga_index(bg);
        vga_cur_attr = (uint8_t)((vga_bg << 4) | (vga_fg & 0x0F));
    }
}

void fb_clear(void) {
    uint64_t bytes_per_pixel;
    uint64_t clear_height;
    uint64_t i;

    if (!fb_graphical) {
        volatile uint16_t *vga = (volatile uint16_t *)vga_text_mem;
        for (i = 0; i < 80 * 25; i++) {
            vga[i] = (uint16_t)(' ' | ((uint16_t)vga_cur_attr << 8));
        }
        fb.cursor_x = 0;
        fb.cursor_y = 0;
        return;
    }

    bytes_per_pixel = fb_pixel_bytes(fb.bpp);
    if (bytes_per_pixel == 0) return;

    clear_height = (fb.height < hw_height) ? fb.height : hw_height;
    if (clear_height == 0) return;

    fb_clear_region(0, clear_height);
    
    fb.cursor_x = 0;
    fb.cursor_y = 0;
    
    if (screen_buffer && screen_buffer_rows > 0) memset(screen_buffer, ' ', screen_buffer_rows * screen_buffer_cols);
    if (screen_fg_buf && screen_buffer_rows > 0) memset(screen_fg_buf, 0xFF, screen_buffer_rows * screen_buffer_cols * sizeof(uint32_t));
    if (screen_bg_buf && screen_buffer_rows > 0) memset(screen_bg_buf, 0, screen_buffer_rows * screen_buffer_cols * sizeof(uint32_t));
    
    cursor_drawn = 0;
    cursor_prev_x = 0;
    cursor_prev_y = 0;
}

void fb_putpixel(uint64_t x, uint64_t y, uint64_t color) {
    uint64_t bytes_per_pixel;
    uint64_t offset;
    uint64_t fb_size;
    uint8_t *p;

    if (x >= hw_width || y >= hw_height) {
        return;
    }
    bytes_per_pixel = fb_pixel_bytes(fb.bpp);
    if (bytes_per_pixel == 0) {
        return;
    }
    offset = y * hw_pitch + x * bytes_per_pixel;
    fb_size = hw_pitch * hw_height;
    if (offset >= fb_size || fb_size - offset < bytes_per_pixel) {
        return;
    }

    p = (uint8_t *)fb.addr + offset;
    fb_store_pixel(p, bytes_per_pixel, fb_encode_color((uint32_t)color));
#if CONFIG_DRIVER_VIRTIO_VGA || CONFIG_DRIVER_VIRTIO_GPU_PCI
    virtio_gpu_mark_dirty(x, y, 1, 1);
#endif
}

void fb_putchar(char c, uint64_t cx, uint64_t cy) {
    const uint8_t *glyph;
    uint64_t px;
    uint64_t py;
    uint64_t bytes_per_pixel;
    uint64_t bytes_per_line;
    uint8_t *base;
    uint32_t fg;
    uint32_t bg;
    uint64_t row;
    uint8_t bits;
    uint32_t *p32;
    uint64_t *p64;
    uint64_t col;
    uint64_t byte_idx;
    uint8_t bit;
    uint8_t *p;
    uint8_t uc;

    if (!fb_graphical) {
        if (cx < 80 && cy < 25) {
            vga_text_mem[cy * 80 + cx] = (uint16_t)((uint8_t)c | ((uint16_t)vga_cur_attr << 8));
        }
        return;
    }

    if (!fb.font || !fb.font->glyphs) {
        return;
    }

    if (cx >= fb.cols || cy >= fb.rows) {
        return;
    }

    if (cursor_drawn) {
        if (cursor_prev_x < fb.cols && cursor_prev_y < fb.rows) {
            fb_render_cursor_rows(cursor_prev_x, cursor_prev_y, 0);
        }
        cursor_drawn = 0;
    }
    
    if (cy < screen_buffer_rows && cx < screen_buffer_cols && screen_buffer) {
        screen_buffer[cy * screen_buffer_cols + cx] = c;
        if ((!screen_fg_buf || !screen_bg_buf) &&
            (fb.fg_color != 0xFFFFFFFFu || fb.bg_color != 0)) {
            fb_ensure_color_buffers();
        }
        if (screen_fg_buf) screen_fg_buf[cy * screen_buffer_cols + cx] = (uint32_t)fb.fg_color;
        if (screen_bg_buf) screen_bg_buf[cy * screen_buffer_cols + cx] = (uint32_t)fb.bg_color;
    }
    if (cx == fb.cursor_x && cy == fb.cursor_y) {
        cursor_char = c;
        cursor_fg = (uint32_t)fb.fg_color;
        cursor_bg = (uint32_t)fb.bg_color;
    }
    
    uc = (uint8_t)c;
    glyph = psf_get_glyph(fb.font, uc);
    if (!glyph) {
        return;
    }
    
    px = cx * fb.font->width;
    py = cy * fb.font->height;

    bytes_per_pixel = fb_pixel_bytes(fb.bpp);
    if (bytes_per_pixel == 0) return;

    bytes_per_line = fb.font->bytesperglyph / fb.font->height;
    if (bytes_per_line == 0) bytes_per_line = (fb.font->width + 7) / 8;

    if (fb.bpp == 32 && fb.font->width == 8 && bytes_per_line == 1) {
        base = (uint8_t *)fb.addr;
        fg = (uint32_t)fb.fg_color;
        bg = (uint32_t)fb.bg_color;
        for (row = 0; row < fb.font->height; row++) {
            bits = glyph[row];
            p32 = (uint32_t *)(base + (py + row) * hw_pitch + px * 4u);
            p64 = (uint64_t *)(void *)p32;
            p64[0] = (uint64_t)((bits & 0x80) ? fg : bg) |
                     (uint64_t)((bits & 0x40) ? fg : bg) << 32;
            p64[1] = (uint64_t)((bits & 0x20) ? fg : bg) |
                     (uint64_t)((bits & 0x10) ? fg : bg) << 32;
            p64[2] = (uint64_t)((bits & 0x08) ? fg : bg) |
                     (uint64_t)((bits & 0x04) ? fg : bg) << 32;
            p64[3] = (uint64_t)((bits & 0x02) ? fg : bg) |
                     (uint64_t)((bits & 0x01) ? fg : bg) << 32;
        }
#if CONFIG_DRIVER_VIRTIO_VGA || CONFIG_DRIVER_VIRTIO_GPU_PCI
        virtio_gpu_mark_dirty(px, py, fb.font->width, fb.font->height);
#endif
        return;
    }

    base = (uint8_t *)fb.addr;
    fg = fb_encode_color((uint32_t)fb.fg_color);
    bg = fb_encode_color((uint32_t)fb.bg_color);
    if (fb.palette_bits == 1 && fg == bg && ((fb.fg_color ^ fb.bg_color) & 0xFFFFFFu)) fg ^= 1u;
    for (row = 0; row < fb.font->height; row++) {
        p = base + (py + row) * hw_pitch + px * bytes_per_pixel;
        for (col = 0; col < fb.font->width; col++) {
            byte_idx = row * bytes_per_line + col / 8;
            bit = 7 - (col % 8);
            fb_store_pixel(p, bytes_per_pixel, (glyph[byte_idx] & (1u << bit)) ? fg : bg);
            p += bytes_per_pixel;
        }
    }
#if CONFIG_DRIVER_VIRTIO_VGA || CONFIG_DRIVER_VIRTIO_GPU_PCI
    virtio_gpu_mark_dirty(px, py, fb.font->width, fb.font->height);
#endif
}

void fb_scroll(void) {
    uint64_t line_height;
    uint64_t copy_height;
    uint64_t bytes_per_pixel;
    uint64_t copy_bytes;
    uint64_t last_row_start;
    uint64_t clear_end;
    uint64_t scroll_rows;
    uint64_t scroll_cols;
    uint64_t col;
    uint64_t row;
    uint64_t x;
    uint64_t saved_fg;
    uint64_t saved_bg;

    if (fb.rows == 0 || fb.cols == 0) {
        return;
    }

    if (!fb_graphical) {
        memmove(vga_text_mem, vga_text_mem + 80, 80 * 24 * sizeof(uint16_t));
        for (x = 0; x < 80; x++) {
            vga_text_mem[24 * 80 + x] = (uint16_t)(' ' | ((uint16_t)vga_cur_attr << 8));
        }
        return;
    }

    if (cursor_drawn) {
        fb_render_cursor_rows(cursor_prev_x, cursor_prev_y, 0);
        cursor_drawn = 0;
    }

    scroll_rows = (fb.rows > 1 && fb.rows <= screen_buffer_rows) ? fb.rows - 1 : 0;
    scroll_cols = fb.cols < screen_buffer_cols ? fb.cols : screen_buffer_cols;

    if (scroll_rows > 0 && scroll_cols > 0 &&
        scroll_rows < screen_buffer_rows && screen_buffer) {
        memmove(screen_buffer, screen_buffer + screen_buffer_cols,
                scroll_rows * screen_buffer_cols * sizeof(char));
        if (screen_fg_buf)
            memmove(screen_fg_buf, screen_fg_buf + screen_buffer_cols,
                    scroll_rows * screen_buffer_cols * sizeof(uint32_t));
        if (screen_bg_buf)
            memmove(screen_bg_buf, screen_bg_buf + screen_buffer_cols,
                    scroll_rows * screen_buffer_cols * sizeof(uint32_t));

        for (col = 0; col < scroll_cols; col++) {
            screen_buffer[(fb.rows - 1) * screen_buffer_cols + col] = ' ';
            if (screen_fg_buf)
                screen_fg_buf[(fb.rows - 1) * screen_buffer_cols + col] =
                    (uint32_t)fb.fg_color;
            if (screen_bg_buf)
                screen_bg_buf[(fb.rows - 1) * screen_buffer_cols + col] =
                    (uint32_t)fb.bg_color;
        }
    }

    if (fb_avoid_vram_reads() && screen_buffer) {
        saved_fg = fb.fg_color;
        saved_bg = fb.bg_color;
        for (row = 0; row < fb.rows && row < screen_buffer_rows; row++) {
            for (col = 0; col < scroll_cols; col++) {
                if (screen_fg_buf) fb.fg_color = screen_fg_buf[row * screen_buffer_cols + col];
                if (screen_bg_buf) fb.bg_color = screen_bg_buf[row * screen_buffer_cols + col];
                fb_putchar(screen_buffer[row * screen_buffer_cols + col], col, row);
            }
        }
        fb.fg_color = saved_fg;
        fb.bg_color = saved_bg;
        if (cursor_prev_y > 0) cursor_prev_y--;
        return;
    }

    line_height = fb.font->height;
    copy_height = (fb.rows - 1) * line_height;

    bytes_per_pixel = fb_pixel_bytes(fb.bpp);
    if (bytes_per_pixel == 0) return;

    copy_bytes = copy_height * hw_pitch;
    memmove((uint8_t *)fb.addr, (uint8_t *)fb.addr + line_height * hw_pitch, copy_bytes);
#if CONFIG_DRIVER_VIRTIO_VGA || CONFIG_DRIVER_VIRTIO_GPU_PCI
    virtio_gpu_mark_dirty(0, 0, hw_width, copy_height);
#endif

    last_row_start = (fb.rows - 1) * line_height;
    clear_end = last_row_start + line_height;
    if (clear_end > hw_height) clear_end = hw_height;
    if (last_row_start < hw_height) {
        fb_clear_region(last_row_start, clear_end);
    }

    if (cursor_prev_y > 0) {
        cursor_prev_y--;
    }
}

void fb_write_char(char c) {
    uint64_t tab_stop;
    uint64_t i;

    if (fb.rows == 0 || fb.cols == 0) {
        return;
    }
    if (c == '\n') {
        fb.cursor_x = 0;
        fb.cursor_y++;
        if (fb.cursor_y >= fb.rows) {
            fb_scroll();
            fb.cursor_y = fb.rows - 1;
            fb_flush();
        }
        return;
    }
    
    if (c == '\r') {
        fb.cursor_x = 0;
        return;
    }
    
    if (c == '\b') {
        if (fb.cursor_x > 0) fb.cursor_x--;
        return;
    }
    
    if (c == '\t') {
        tab_stop = 8 - (fb.cursor_x % 8);
        for (i = 0; i < tab_stop; i++) {
            fb_write_char(' ');
        }
        return;
    }
    
    fb_putchar(c, fb.cursor_x, fb.cursor_y);
    fb.cursor_x++;
    
    if (fb.cursor_x >= fb.cols) {
        fb.cursor_x = 0;
        fb.cursor_y++;
        if (fb.cursor_y >= fb.rows) {
            fb_scroll();
            fb.cursor_y = fb.rows - 1;
        }
    }
    fb_flush();
}

void fb_write_string(const char *str) {
    while (*str) {
        fb_write_char(*str++);
    }
}

void fb_update_cursor_buffered(void) {
    char cell_char;
    uint8_t cell_attr;
    uint8_t fg_index;
    uint8_t bg_index;
    int refresh_cell;

    if (!fb_graphical) {
        vga_text_update_cursor(fb.cursor_x, fb.cursor_y);
        return;
    }

    refresh_cell = cursor_prev_x != fb.cursor_x || cursor_prev_y != fb.cursor_y;
    if (cursor_drawn && refresh_cell) {
        if (cursor_prev_x < fb.cols && cursor_prev_y < fb.rows) {
            fb_render_cursor_rows(cursor_prev_x, cursor_prev_y, 0);
        }
        cursor_drawn = 0;
    }
    if (cursor_drawn && (!cursor_visible || cursor_hidden_by_app)) {
        if (cursor_prev_x < fb.cols && cursor_prev_y < fb.rows) {
            fb_render_cursor_rows(cursor_prev_x, cursor_prev_y, 0);
        }
        cursor_drawn = 0;
    }
    if (cursor_visible && !cursor_hidden_by_app && !cursor_drawn && fb.cursor_x < fb.cols && fb.cursor_y < fb.rows) {
        if (refresh_cell) {
            cursor_char = ' ';
            cursor_fg = (uint32_t)fb.fg_color;
            cursor_bg = (uint32_t)fb.bg_color;
            if (screen_buffer && fb.cursor_y < screen_buffer_rows &&
                fb.cursor_x < screen_buffer_cols) {
                cursor_char = screen_buffer[fb.cursor_y * screen_buffer_cols + fb.cursor_x];
                if (screen_fg_buf)
                    cursor_fg = screen_fg_buf[fb.cursor_y * screen_buffer_cols + fb.cursor_x];
                if (screen_bg_buf)
                    cursor_bg = screen_bg_buf[fb.cursor_y * screen_buffer_cols + fb.cursor_x];
            } else if (console_is_initialized() &&
                       console_get_cell(console_get_current(), fb.cursor_x,
                                        fb.cursor_y, &cell_char, &cell_attr) == 0) {
                fg_index = (cell_attr >> 4) & 0x0F;
                bg_index = cell_attr & 0x0F;
                cursor_char = cell_char;
                cursor_fg = (uint32_t)console_ansi_color(fg_index & 7,
                                                         fg_index >= 8);
                cursor_bg = (uint32_t)console_ansi_color(bg_index & 7,
                                                         bg_index >= 8);
            }
        }
        fb_render_cursor_rows(fb.cursor_x, fb.cursor_y, 1);
        cursor_prev_x = fb.cursor_x;
        cursor_prev_y = fb.cursor_y;
        cursor_drawn = 1;
    }
}

void fb_update_cursor(void) {
    fb_update_cursor_buffered();
    fb_flush();
}

extern void console_tick_redraw(void);

static uint64_t last_cursor_tick;
#if CONFIG_DRIVER_VIRTIO_VGA || CONFIG_DRIVER_VIRTIO_GPU_PCI
static uint64_t last_flush_tick;
#endif

uint64_t fb_next_tick(void) {
    uint64_t next;

    if (console_redraw_busy()) return 0;
    next = last_cursor_tick + pit_ms_to_ticks(500);
#if CONFIG_DRIVER_VIRTIO_VGA || CONFIG_DRIVER_VIRTIO_GPU_PCI
    if (virtio_gpu_dirty() && last_flush_tick + pit_ms_to_ticks(16) < next)
        next = last_flush_tick + pit_ms_to_ticks(16);
#endif
    return next;
}

void fb_tick(void) {
    uint64_t now;
    uint64_t interval;
    uint64_t periods;

    now = pit_get_ticks();
    interval = pit_ms_to_ticks(500);
    if (!interval) interval = 1;
    if (now - last_cursor_tick >= interval) {
        periods = (now - last_cursor_tick) / interval;
        last_cursor_tick += periods * interval;
        if (periods & 1) cursor_visible = !cursor_visible;
        fb_update_cursor();
    }
    console_tick_redraw();
#if CONFIG_DRIVER_VIRTIO_VGA || CONFIG_DRIVER_VIRTIO_GPU_PCI
    if (!virtio_gpu_dirty()) return;
    interval = pit_ms_to_ticks(16);
    if (!interval) interval = 1;
    if (now - last_flush_tick >= interval) {
        last_flush_tick = now;
        virtio_gpu_flush();
    }
#endif
}

framebuffer_t *fb_get(void) {
    return &fb;
}

void fb_set_cursor_hidden(int hidden) {
    cursor_hidden_by_app = hidden;
    fb_update_cursor();
}

int fb_set_mode(uint64_t width, uint64_t height, uint64_t refresh_rate, uint64_t bpp) {
    uint64_t font_width;
    uint64_t font_height;
#if CONFIG_DRIVER_VGA
    uint64_t req_width;
    uint64_t req_height;
#endif
    int hw_changed;
    uint64_t new_pitch;
    uint8_t new_bpp;
    uint8_t palette_bits;
#if CONFIG_DRIVER_VGA
    uint16_t try_bpps[3];
    uint16_t scanout_bpp;
    int mode_result;
    int i;
    uint16_t bpp_try;
    uint64_t candidate_h;
    int attempts_h;
    uint64_t candidate_w;
    int attempts_w;
    uint64_t next_w;
    uint64_t next_h;
#endif
    uint64_t row;
    uint64_t col;
    uint64_t fb_size;
    uint64_t bytes_per_pixel;
    uint64_t fb_phys;
    uint64_t num_pages;
    uint64_t page_idx;
    uint64_t phys;
    uint64_t virt;
    uint64_t line_pixels;
    uint64_t effective_width;
    uint64_t old_mapped_pages;
    uint64_t batch_size;
    uint64_t batch_start;
    uint64_t batch_end;
#if CONFIG_DRIVER_VIRTIO_VGA || CONFIG_DRIVER_VIRTIO_GPU_PCI
    uint64_t virtio_fb_phys;
    uint64_t old_cols;
#endif

    if (original_fb_width == 0 || original_fb_height == 0) {
        return -3;
    }

    if (!fb_graphical) {
        return -3;
    }

    font_width = (fb.font && fb.font->width) ? fb.font->width : 8;
    font_height = (fb.font && fb.font->height) ? fb.font->height : 16;
    if (font_width == 0) font_width = 8;
    if (font_height == 0) font_height = 16;

    if (width < font_width || height < font_height) {
        return -2;
    }

    if (bpp && bpp != 1 && bpp != 4 && bpp != 8 && bpp != 15 &&
        bpp != 16 && bpp != 24 && bpp != 32)
        return -EINVAL;
    palette_bits = bpp <= 8 ? (uint8_t)bpp : 0;

#if CONFIG_DRIVER_VIRTIO_VGA || CONFIG_DRIVER_VIRTIO_GPU_PCI
    if (virtio_gpu_is_available()) {
        if (bpp && bpp != 32) return -EOPNOTSUPP;
        old_cols = fb.cols;
        if (virtio_gpu_set_mode(width, height, &virtio_fb_phys) < 0) return -5;
        if (fb_init(virtio_fb_phys, width, height, width * 4, 32, 1) < 0) return -6;
        if (console_is_initialized()) {
            if (old_cols != fb.cols) console_rewrap_all(old_cols, fb.cols, fb.rows);
            console_clamp_cursors(fb.cols, fb.rows);
            console_force_redraw();
            fb_reclaim_unused();
        }
        virtio_gpu_flush();
        return 0;
    }
#endif

#if CONFIG_DRIVER_VGA
    req_width = width;
    req_height = height;
#endif

    hw_changed = 0;
    new_pitch = hw_pitch;
    new_bpp = fb.bpp;

#if CONFIG_DRIVER_VGA
    if (bpp && (bga_is_available() || vga_is_cirrus())) {
        if (width > UINT16_MAX || height > UINT16_MAX) return -EOPNOTSUPP;
        scanout_bpp = palette_bits ? 8 : (uint16_t)bpp;
        mode_result = -1;
        if (bga_is_available())
            mode_result = bga_set_mode((uint16_t)width, (uint16_t)height, scanout_bpp, &new_pitch);
        if (mode_result && vga_is_cirrus())
            mode_result = vga_set_mode((uint16_t)width, (uint16_t)height, scanout_bpp, &new_pitch);
        if (mode_result) return -EOPNOTSUPP;
        hw_changed = 1;
        new_bpp = (uint8_t)scanout_bpp;
    }

    if (!bpp && bga_is_available()) {
        try_bpps[0] = 32;
        try_bpps[1] = 24;
        try_bpps[2] = 16;
        for (i = 0; i < 3 && !hw_changed; i++) {
            bpp_try = try_bpps[i];
            candidate_h = req_height;
            attempts_h = 0;
            while (candidate_h >= font_height && attempts_h < 64 && !hw_changed) {
                candidate_w = req_width;
                attempts_w = 0;
                while (candidate_w >= font_width && attempts_w < 64 && !hw_changed) {
                    if (bga_set_mode((uint16_t)candidate_w, (uint16_t)candidate_h, bpp_try, &new_pitch) == 0) {
                        hw_changed = 1;
                        new_bpp = (uint8_t)bpp_try;
                        width = candidate_w;
                        height = candidate_h;
                        break;
                    }
                    next_w = decrease_width_step(candidate_w, font_width);
                    if (next_w == 0 || next_w == candidate_w) break;
                    candidate_w = next_w;
                    attempts_w++;
                }
                if (hw_changed) break;
                next_h = decrease_step(candidate_h, font_height);
                if (next_h == 0 || next_h == candidate_h) break;
                candidate_h = next_h;
                attempts_h++;
            }
        }
    }

    if (!bpp && !hw_changed && vga_is_cirrus()) {
        try_bpps[0] = 32;
        try_bpps[1] = 24;
        try_bpps[2] = 16;
        for (i = 0; i < 3 && !hw_changed; i++) {
            bpp_try = try_bpps[i];
            candidate_h = req_height;
            attempts_h = 0;
            while (candidate_h >= font_height && attempts_h < 64 && !hw_changed) {
                candidate_w = req_width;
                attempts_w = 0;
                while (candidate_w >= font_width && attempts_w < 64 && !hw_changed) {
                    if (vga_set_mode((uint16_t)candidate_w, (uint16_t)candidate_h, bpp_try, &new_pitch) == 0) {
                        hw_changed = 1;
                        new_bpp = (uint8_t)bpp_try;
                        width = candidate_w;
                        height = candidate_h;
                        break;
                    }
                    next_w = decrease_width_step(candidate_w, font_width);
                    if (next_w == 0 || next_w == candidate_w) break;
                    candidate_w = next_w;
                    attempts_w++;
                }
                if (hw_changed) break;
                next_h = decrease_step(candidate_h, font_height);
                if (next_h == 0 || next_h == candidate_h) break;
                candidate_h = next_h;
                attempts_h++;
            }
        }
    }
#endif

    if (!hw_changed) {
        if (bpp && (palette_bits ? palette_bits != fb.palette_bits : bpp != fb.bpp))
            return -EOPNOTSUPP;
        if (width > hw_width) width = hw_width;
        if (height > hw_height) height = hw_height;
        if (font_width) {
            width = (width / font_width) * font_width;
        }
        if (font_height) {
            height = (height / font_height) * font_height;
        }
        if (width == 0 || height == 0) {
            return -2;
        }
    }

    (void)row;
    (void)col;

    if (hw_changed) {
        fb_size = new_pitch * height;
        if (fb_vram_bytes && fb_size > fb_vram_bytes) {
            return -5;
        }

        bytes_per_pixel = fb_pixel_bytes(new_bpp);
        if (bytes_per_pixel == 0) {
            return -6;
        }

        old_mapped_pages = mapped_pages_count;
        
        hw_pitch = new_pitch;
        hw_height = height;
        hw_width = new_pitch / bytes_per_pixel;

        fb.pitch = new_pitch;
        fb.bpp = new_bpp;
        fb.palette_bits = palette_bits;
#if CONFIG_DRIVER_VGA
        if (palette_bits) fb_program_palette(palette_bits);
#endif
        original_fb_width = hw_width;
        original_fb_height = height;
        original_fb_pitch = new_pitch;
        original_fb_size = new_pitch * height;

        fb_phys = (uint64_t)fb.phys_addr;
        num_pages = (fb_size + 0xFFF) / 0x1000;

        if (num_pages > old_mapped_pages) {
            batch_size = 64;

            for (batch_start = old_mapped_pages; batch_start < num_pages; batch_start += batch_size) {
                batch_end = batch_start + batch_size;
                if (batch_end > num_pages) batch_end = num_pages;

                for (page_idx = batch_start; page_idx < batch_end; page_idx++) {
                    phys = fb_phys + (page_idx * 0x1000);
                    virt = (KERNEL_VMA + 0x20000000ULL) + (page_idx * 0x1000);
                    vmm_map_page(virt, phys, fb_map_flags);
                    tlb_flush_page(virt);
                }

                memory_barrier();
                asm volatile("pause; pause; pause; pause; pause; pause; pause; pause");
            }
        } else {
            for (page_idx = 0; page_idx < num_pages; page_idx++) {
                phys = fb_phys + (page_idx * 0x1000);
                virt = (KERNEL_VMA + 0x20000000ULL) + (page_idx * 0x1000);
                vmm_map_page(virt, phys, fb_map_flags);
                if ((page_idx & 0x1F) == 0x1F) {
                    tlb_flush_page(virt);
                    asm volatile("pause; pause");
                }
            }
        }

        mapped_pages_count = num_pages;

        tlb_flush_all();
        smp_tlb_flush_all_sync();
        memory_barrier();

        asm volatile("pause; pause; pause; pause; pause; pause; pause; pause");

        vram_addr = (uint64_t *)(KERNEL_VMA + 0x20000000ULL);
        fb.addr = vram_addr;
    }

    if (refresh_rate > 0) {
        fb.refresh_rate = refresh_rate;
    }

    bytes_per_pixel = fb_pixel_bytes(fb.bpp);
    if (bytes_per_pixel == 0 || hw_pitch == 0) {
        return -6;
    }

    line_pixels = hw_pitch / bytes_per_pixel;
    if (line_pixels == 0) {
        return -6;
    }

    if (fb.font && fb.font->height) {
        height = (height / fb.font->height) * fb.font->height;
        if (height == 0) {
            return -2;
        }
    }

    effective_width = width;
    if (effective_width > line_pixels) {
        effective_width = line_pixels;
    }
    if (fb.font && fb.font->width) {
        effective_width = (effective_width / fb.font->width) * fb.font->width;
        if (effective_width == 0) {
            return -2;
        }
    }

    if (fb.font && fb.font->width && fb.font->height) {
        uint64_t old_cols;
        uint64_t new_cols_val;
        uint64_t new_rows_val;

        old_cols = fb.cols;
        new_cols_val = effective_width / fb.font->width;
        new_rows_val = height / fb.font->height;
        if (new_cols_val == 0 || new_rows_val == 0) {
            return -2;
        }
        if (!console_is_initialized() || screen_buffer)
            fb_grow_screen_buffer(new_rows_val, new_cols_val);

        if (console_is_initialized() && old_cols != new_cols_val) {
            console_rewrap_all(old_cols, new_cols_val, new_rows_val);
        }

        fb.cols = new_cols_val;
        fb.rows = new_rows_val;
    }

    if (fb.cols == 0 || fb.rows == 0) {
        return -2;
    }

    fb.width = effective_width;
    fb.height = height;
    console_clamp_cursors(fb.cols, fb.rows);

    if (fb.cursor_x >= fb.cols) fb.cursor_x = fb.cols - 1;
    if (fb.cursor_y >= fb.rows) fb.cursor_y = fb.rows - 1;

    cursor_drawn = 0;
    cursor_prev_x = 0;
    cursor_prev_y = 0;

    fb_clear_region(0, hw_height);

    if (console_is_initialized()) {
        console_force_redraw();
        return 0;
    }

    fb.cursor_x = 0;
    fb.cursor_y = 0;

    return 0;
}

int fb_get_info(uint64_t *width, uint64_t *height, uint64_t *bpp, uint64_t *refresh_rate) {
    if (!width || !height || !bpp) {
        return -1; 
    }
    
    *width = fb.width;
    *height = fb.height;
    *bpp = fb.bpp;
    
    if (refresh_rate) {
        *refresh_rate = fb.refresh_rate;
    }
    
    return 0; 
}

static inline void map_physical_page(uint64_t phys) {
    uint64_t page;
    if (phys == 0) {
        return;
    }
    page = phys & ~0xFFFu;
    vmm_map_page(page + KERNEL_VMA, page, 0x003);
}


int fb_get_caps(uint64_t *out_words, uint64_t words) {
    uint64_t font_w;
    uint64_t font_h;
    uint64_t flags;

    if (!out_words || words < 16) {
        return -1;
    }

    font_w = (fb.font && fb.font->width) ? fb.font->width : 8;
    font_h = (fb.font && fb.font->height) ? fb.font->height : 16;
    if (font_w == 0) font_w = 8;
    if (font_h == 0) font_h = 16;

    flags = 0;
#if CONFIG_DRIVER_VGA
    if (bga_is_available()) {
        flags |= 1u;
        flags |= 2u;
    } else if (vga_is_cirrus()) {
        flags |= 1u;
        flags |= 4u;
    }
#endif

    out_words[0] = fb.width;
    out_words[1] = fb.height;
    out_words[2] = (uint64_t)fb.bpp;
    out_words[3] = fb.pitch;
    out_words[4] = fb.cols;
    out_words[5] = fb.rows;
    out_words[6] = font_w;
    out_words[7] = font_h;
    out_words[8] = hw_width;
    out_words[9] = hw_height;
    out_words[10] = hw_pitch;
    out_words[11] = fb_vram_bytes;
    out_words[12] = flags;
    out_words[13] = fb.refresh_rate;
    out_words[14] = 0;
    out_words[15] = fb.palette_bits ? 1u << fb.palette_bits : 0;

    return 0;
}
