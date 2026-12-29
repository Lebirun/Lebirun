#include "syscall_defs.h"
#include <lebirun/creds.h>

static int fb_admin_ok(void) {
    return current_task && creds_has_capability(current_task, 21);
}

static int sys_fb_putpixel(int x, const char *y_ptr, int color) {
    uint64_t y;
    if (!fb_admin_ok()) return -EPERM;
    y = (uint64_t)(uintptr_t)y_ptr;
    fb_putpixel((uint64_t)x, y, (uint64_t)color);
    return 0;
}

static int sys_fb_setcolors(int fg, const char *bg_ptr, int unused) {
    (void)unused;
    if (!fb_admin_ok()) return -EPERM;
    uint64_t bg = (uint64_t)(uintptr_t)bg_ptr;
    fb_set_colors((uint64_t)fg, bg);
    return 0;
}

static int sys_fb_getinfo(uint64_t info_ptr, const char *unused1, int unused2) {
    (void)unused1; (void)unused2;
    framebuffer_t *fb = fb_get();
    uint32_t info[8];

    info[0] = (uint32_t)fb->width;
    info[1] = (uint32_t)fb->height;
    info[2] = (uint32_t)fb->bpp;
    info[3] = fb->font ? (uint32_t)fb->font->height : 16;
    info[4] = (uint32_t)fb->rows;
    info[5] = (uint32_t)fb->cursor_y;
    info[6] = fb->font ? (uint32_t)fb->font->width : 8;
    info[7] = (uint32_t)fb->cols;
    return copy_to_user((void *)(uintptr_t)info_ptr, info, sizeof(info)) < 0 ?
           -EFAULT : 0;
}

static int sys_fb_clear(int unused1, const char *unused2, int unused3) {
    (void)unused1; (void)unused2; (void)unused3;
    if (!fb_admin_ok()) return -EPERM;
    fb_clear();
    return 0;
}

static int sys_fb_set_mode_bpp(uint64_t width, uint64_t height, uint64_t refresh_rate,
                               uint64_t bpp) {
    int result;
    framebuffer_t *fb;
    struct kernel_winsize previous;
    struct kernel_winsize size;
    int ci;

    if (!fb_admin_ok()) return -EPERM;
    if (!width || !height) {
        return -EINVAL;
    }

    fb = fb_get();
    previous = (struct kernel_winsize){fb->rows, fb->cols, fb->width, fb->height};
    result = fb_set_mode(width, height, refresh_rate, bpp);
    if (result) return result;
    size = (struct kernel_winsize){fb->rows, fb->cols, fb->width, fb->height};
    if (memcmp(&size, &previous, sizeof(size)) != 0)
        for (ci = 0; ci < tty_count; ci++) tty_set_winsize(ci, &size);
    return 0;
}

static int sys_fb_set_mode(int width, const char *height_ptr, int refresh_rate) {
    if (width <= 0) return -EINVAL;
    return sys_fb_set_mode_bpp((uint64_t)width, (uint64_t)(uintptr_t)height_ptr,
                               (uint64_t)refresh_rate, 0);
}

static int sys_fb_get_detailed_info(uint64_t info_ptr, const char *unused1,
                                    int unused2) {
    (void)unused1; (void)unused2;
    uint32_t info[4];
    uint64_t width, height, bpp, refresh_rate;
    
    int result = fb_get_info(&width, &height, &bpp, &refresh_rate);
    if (result != 0) {
        return result;
    }
    
    info[0] = (uint32_t)width;
    info[1] = (uint32_t)height;
    info[2] = (uint32_t)bpp;
    info[3] = (uint32_t)refresh_rate;
    
    return copy_to_user((void *)(uintptr_t)info_ptr, info, sizeof(info)) < 0 ?
           -EFAULT : 0;
}

static int sys_fb_get_caps(uint64_t info_ptr, const char *words_ptr,
                           int unused2) {
    uint64_t words;
    uint32_t out[16];
    uint64_t buffer[16];
    uint64_t i;
    uint64_t copy_count;
    int ret;

    (void)unused2;
    words = (uint64_t)(uintptr_t)words_ptr;

    if (words < 16) {
        return -EINVAL;
    }

    copy_count = words;
    if (copy_count > 16) {
        copy_count = 16;
    }

    ret = fb_get_caps(buffer, copy_count);
    if (ret != 0) {
        return ret;
    }

    for (i = 0; i < copy_count; i++) {
        out[i] = (uint32_t)buffer[i];
    }
    return copy_to_user((void *)(uintptr_t)info_ptr, out,
                        copy_count * sizeof(out[0])) < 0 ? -EFAULT : 0;
}

void syscalls_fb_init(void) {
    syscall_table_set(SYSCALL_FB_PUTPIXEL, (void *)(sys_fb_putpixel));
    syscall_table_set(SYSCALL_FB_SETCOLORS, (void *)(sys_fb_setcolors));
    syscall_table_set(SYSCALL_FB_GETINFO, (void *)(sys_fb_getinfo));
    syscall_table_set(SYSCALL_FB_CLEAR, (void *)(sys_fb_clear));
    syscall_table_set(SYSCALL_FB_SET_MODE, (void *)(sys_fb_set_mode));
    syscall_table_set(SYSCALL_FB_SET_MODE_BPP, (void *)(sys_fb_set_mode_bpp));
    syscall_table_set(SYSCALL_FB_GET_DETAILED_INFO, (void *)(sys_fb_get_detailed_info));
    syscall_table_set(SYSCALL_FB_GET_CAPS, (void *)(sys_fb_get_caps));
}
