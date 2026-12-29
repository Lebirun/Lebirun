#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include <lebirun/tty.h>
#include <lebirun/framebuffer.h>
#include <lebirun/psf.h>
#include <lebirun/console.h>
#include <lebirun/io.h>
#include <lebirun/common.h>
#include <lebirun/mem_map.h>
#include <lebirun/vring.h>

#include "vga.h"

static const size_t VGA_WIDTH = 80;
static const size_t VGA_HEIGHT = 25;
static uint16_t* const VGA_MEMORY = (uint16_t*) (0xB8000 + KERNEL_VMA);

static size_t terminal_row;
static size_t terminal_column;
static uint8_t terminal_color;
extern char _boot_console_start[];
extern char _kernel_init_optional_end[];
static size_t boot_console_size;
static bool use_framebuffer = false;
static psf_font_t loaded_font;

void serial_putchar(char c) {
    serial_putchar_locked(c);
}

static void terminal_updatecursor(void) {
    uint16_t pos;

    if (use_framebuffer) {
        fb_update_cursor();
        return;
    }
    pos = terminal_row * VGA_WIDTH + terminal_column;
    outb(0x3D4, 14);
    outb(0x3D5, (pos >> 8) & 0xFF);
    outb(0x3D4, 15);
    outb(0x3D5, pos & 0xFF);
    outb(0x3D4, 0x0A);
    outb(0x3D5, (inb(0x3D5) & 0xC0) | 14);
    outb(0x3D4, 0x0B);
    outb(0x3D5, (inb(0x3D5) & 0xE0) | 15);
}

void KERNEL_EARLY_INIT terminal_initialize(void) {
	size_t index;
	uint16_t blank;

	serial_init();
	terminal_row = 0;
	terminal_column = 0;
	terminal_color = vga_entry_color(VGA_COLOR_LIGHT_GREY, VGA_COLOR_BLACK);
	boot_console_size = 0;
	blank = vga_entry(' ', terminal_color);
	for (index = 0; index < VGA_WIDTH * VGA_HEIGHT; index++)
		VGA_MEMORY[index] = blank;
	terminal_updatecursor();
}

void KERNEL_EARLY_INIT terminal_init_fb(uint64_t addr, uint64_t width, uint64_t height, uint64_t pitch, uint8_t bpp, uint8_t type) {
    if (fb_init(addr, width, height, pitch, bpp, type) == 0) {
        use_framebuffer = true;
        fb_set_colors(0xFFAAAAAA, 0xFF000000);
    }
}

void terminal_setcolor(uint8_t color) {
	terminal_color = color;
}

void terminal_putentryat(unsigned char c, uint8_t color, size_t x, size_t y) {
	size_t index;

	index = y * VGA_WIDTH + x;
	VGA_MEMORY[index] = vga_entry(c, color);
}
void terminal_scroll(void) {
    size_t bytes;
    size_t last_row;
    size_t x;

    if (use_framebuffer) {
        fb_scroll();
        return;
    }
	bytes = VGA_WIDTH * (VGA_HEIGHT - 1) * sizeof(uint16_t);
	memmove(VGA_MEMORY, VGA_MEMORY + VGA_WIDTH, bytes);
	last_row = VGA_HEIGHT - 1;
	for (x = 0; x < VGA_WIDTH; x++) {
		terminal_putentryat(' ', terminal_color, x, last_row);
	}
}

void KERNEL_EARLY_INIT terminal_replay_boot_log(void) {
    size_t size;

    size = boot_console_size;
    boot_console_size = SIZE_MAX;
    if (size && size != SIZE_MAX && console_is_initialized())
        console_write_to_fb_only(0, _boot_console_start, size);
}

void terminal_putchar(char c) {
    terminal_write(&c, 1);
}

void terminal_write(const char *data, size_t size) {
    size_t i;
    size_t capacity;
    size_t drop;
    unsigned char c;

    if (!size) return;
    if (console_is_initialized()) {
        console_write_to(0, data, size);
        return;
    }

    capacity = (uintptr_t)_kernel_init_optional_end - (uintptr_t)_boot_console_start;
    if (boot_console_size != SIZE_MAX && size <= capacity) {
        if (boot_console_size > capacity - size) {
            drop = boot_console_size - (capacity - size);
            while (drop < boot_console_size && _boot_console_start[drop - 1] != '\n')
                drop++;
            boot_console_size -= drop;
            memmove(_boot_console_start, _boot_console_start + drop, boot_console_size);
        }
        memcpy(_boot_console_start + boot_console_size, data, size);
        boot_console_size += size;
    }
    for (i = 0; i < size; i++) {
        c = (unsigned char)data[i];
        if (use_framebuffer) {
            fb_write_char((char)c);
            continue;
        }
        if (c == '\b') {
            if (terminal_column) terminal_column--;
            continue;
        }
        if (c != '\n') {
            terminal_putentryat(c, terminal_color, terminal_column, terminal_row);
            if (++terminal_column < VGA_WIDTH) continue;
        }
        terminal_column = 0;
        if (++terminal_row == VGA_HEIGHT) {
            terminal_scroll();
            terminal_row = VGA_HEIGHT - 1;
        }
    }
    if (!use_framebuffer) terminal_updatecursor();
    serial_write_direct(data, size);
}

void terminal_writestring(const char* data) {
	terminal_write(data, strlen(data));
}

int KERNEL_EARLY_INIT terminal_load_psf_font(const void *data, size_t size) {
    psf_font_t font;

    if (!use_framebuffer) {
        return -1;
    }
    if (psf_load(data, size, &font) == 0) {
        psf_free(&loaded_font);
        loaded_font = font;
        fb_set_font(&loaded_font);
        return 0;
    }
    return -1;
}

int KERNEL_EARLY_INIT terminal_load_embedded_font(const void *glyphs, size_t size) {
    if (!use_framebuffer || !glyphs || size != 4096) return -1;
    psf_free(&loaded_font);
    loaded_font.version = 1;
    loaded_font.width = 8;
    loaded_font.height = 16;
    loaded_font.bytesperglyph = 16;
    loaded_font.numglyph = 256;
    loaded_font.glyphs = (uint8_t *)glyphs;
    loaded_font.unicode_table = NULL;
    loaded_font.unicode_table_size = 0;
    loaded_font.owns_data = 0;
    fb_set_font(&loaded_font);
    return 0;
}
