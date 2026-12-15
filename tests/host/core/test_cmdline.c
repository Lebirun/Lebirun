#include <string.h>

#include <lebirun/cmdline.h>
#include <lebirun/mem_map.h>

#include "host.h"

static void test_boot_defaults(void)
{
    cmdline_parse(NULL);
    assert(strcmp(cmdline_get(), "") == 0);
    assert(strcmp(cmdline_get_init(), "/init") == 0);
    assert(cmdline_get_root() == NULL);
    assert(cmdline_get_consoles() == 2 && cmdline_get_lke() == 1);
    assert(cmdline_get_text_mode() == 0);
    assert(!cmdline_has_screen_resolution());
    assert(cmdline_get_screen_width() == 1024 && cmdline_get_screen_height() == 768);
    kfree((void *)cmdline_get());
}

static void test_boot_overrides_and_reclaim(void)
{
    const char expected[] = "preinit=/other  init=/sbin/init root=/dev/sda2 consoles=3 text=1 screen.res=1280X720 lke=0";
    char source[sizeof(expected)];

    memcpy(source, expected, sizeof(source));
    cmdline_parse(source);
    memset(source, 0, sizeof(source));
    assert(strcmp(cmdline_get(), expected) == 0);
    assert(strcmp(cmdline_get_init(), "/sbin/init") == 0);
    assert(strcmp(cmdline_get_root(), "/dev/sda2") == 0);
    assert(cmdline_get_consoles() == 3 && cmdline_get_lke() == 0);
    assert(cmdline_get_text_mode() == 1);
    assert(cmdline_has_screen_resolution());
    assert(cmdline_get_screen_width() == 1280 && cmdline_get_screen_height() == 720);
    cmdline_reclaim_boot_values();
    assert(strcmp(cmdline_get_init(), "/init") == 0 && cmdline_get_root() == NULL);
    assert(strcmp(cmdline_get(), expected) == 0 && cmdline_get_consoles() == 3);
    kfree((void *)cmdline_get());
}

static void test_invalid_boot_values(void)
{
    cmdline_parse("screen.res=800x0 root= consoles=0");
    assert(cmdline_get_root() == NULL && cmdline_get_consoles() == 1);
    assert(!cmdline_has_screen_resolution());
    assert(cmdline_get_screen_width() == 1024 && cmdline_get_screen_height() == 768);
    cmdline_reclaim_boot_values();
    kfree((void *)cmdline_get());
}

int main(void)
{
    RUN(test_boot_defaults);
    RUN(test_boot_overrides_and_reclaim);
    RUN(test_invalid_boot_values);
    return 0;
}
