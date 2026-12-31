#include <string.h>

#include <lebirun/fsname.h>

#include "host.h"

static void test_conversion(void)
{
    const char name[] = "A\xc3\xa9\xe2\x82\xac\xf0\x9f\x98\x80.txt";
    const uint16_t expected[] = {
        'A', 0x00e9, 0x20ac, 0xd83d, 0xde00, '.', 't', 'x', 't'
    };
    uint16_t encoded[FSNAME_MAX];
    char decoded[sizeof(name)];
    int units;

    units = fsname_to_utf16(name, encoded);
    assert(units == (int)(sizeof(expected) / sizeof(expected[0])));
    assert(memcmp(encoded, expected, sizeof(expected)) == 0);

    memset(decoded, 0x7f, sizeof(decoded));
    fsname_to_utf8(expected, units, decoded);
    assert(memcmp(decoded, name, sizeof(name)) == 0);
}

static void test_invalid_names(void)
{
    uint16_t encoded[FSNAME_MAX];

    assert(fsname_to_utf16("", encoded) == -1);
    assert(fsname_to_utf16(".", encoded) == -1);
    assert(fsname_to_utf16("..", encoded) == -1);
    assert(fsname_to_utf16("dir/file", encoded) == -1);
    assert(fsname_to_utf16("name\n", encoded) == -1);
    assert(fsname_to_utf16("\x80", encoded) == -1);
    assert(fsname_to_utf16("\xc0\xae", encoded) == -1);
    assert(fsname_to_utf16("\xe0\x81\xae", encoded) == -1);
    assert(fsname_to_utf16("\xf0\x80\x82\xae", encoded) == -1);
    assert(fsname_to_utf16("\xe2\x82", encoded) == -1);
    assert(fsname_to_utf16("\xed\xa0\x80", encoded) == -1);
    assert(fsname_to_utf16("\xf4\x90\x80\x80", encoded) == -1);
}

static void test_length_limit(void)
{
    const char supplementary[] = "\xf0\x9f\x98\x80";
    uint16_t encoded[FSNAME_MAX];
    char name[FSNAME_MAX + sizeof(supplementary)];

    memset(name, 'a', FSNAME_MAX);
    name[FSNAME_MAX] = '\0';
    assert(fsname_to_utf16(name, encoded) == FSNAME_MAX);

    name[FSNAME_MAX] = 'a';
    name[FSNAME_MAX + 1] = '\0';
    assert(fsname_to_utf16(name, encoded) == -1);

    memcpy(name + FSNAME_MAX - 2, supplementary, sizeof(supplementary));
    assert(fsname_to_utf16(name, encoded) == FSNAME_MAX);

    name[FSNAME_MAX - 2] = 'a';
    memcpy(name + FSNAME_MAX - 1, supplementary, sizeof(supplementary));
    assert(fsname_to_utf16(name, encoded) == -1);
}

int main(void)
{
    RUN(test_conversion);
    RUN(test_invalid_names);
    RUN(test_length_limit);
    return 0;
}
