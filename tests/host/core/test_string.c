#include <limits.h>
#include <string.h>

#include "host.h"

static void test_memory_copy_and_fill(void)
{
    unsigned char source[80];
    unsigned char target[80];
    size_t i;
    size_t size;

    for (i = 0; i < sizeof(source); i++) source[i] = (unsigned char)i;
    for (size = 0; size < sizeof(target) - 2; size++) {
        assert(memset(target, 0x7f, sizeof(target)) == target);
        assert(memcpy(target + 1, source + 2, size) == target + 1);
        assert(memcmp(target + 1, source + 2, size) == 0);
        assert(target[0] == 0x7f && target[size + 1] == 0x7f);
    }
}

static void test_overlapping_move(void)
{
    char text[] = "0123456789abcdefghij";

    assert(memmove(text + 3, text, 14) == text + 3);
    assert(strcmp(text, "0120123456789abcdhij") == 0);
    assert(memmove(text, text + 3, 14) == text);
    assert(strncmp(text, "0123456789abcd", 14) == 0);
}

static void test_formatting_and_truncation(void)
{
    char text[64];
    char short_text[5];
    const char slice[] = { 'a', 'b', 'c' };
    const char expected[] = "-9223372036854775808 0x2a abc   +7";

    assert(snprintf(text, sizeof(text), "%lld 0x%x %-5.3s %+d",
                    LLONG_MIN, 42u, "abcdef", 7) == (int)sizeof(expected) - 1);
    assert(strcmp(text, expected) == 0);
    assert(snprintf(short_text, sizeof(short_text), "%08x!", 42u) == 9);
    assert(strcmp(short_text, "0000") == 0);
    assert(snprintf(NULL, 0, "%s:%u", "test", 42u) == 7);
    assert(snprintf(text, sizeof(text), "%.*s:%+06d:%016llX",
                    3, slice, 42, ULLONG_MAX) == 27);
    assert(strcmp(text, "abc:+00042:FFFFFFFFFFFFFFFF") == 0);
    assert(snprintf(short_text, sizeof(short_text), "%-1000000s", "ab") == 1000000);
    assert(strcmp(short_text, "ab  ") == 0);
}

int main(void)
{
    RUN(test_memory_copy_and_fill);
    RUN(test_overlapping_move);
    RUN(test_formatting_and_truncation);
    return 0;
}
