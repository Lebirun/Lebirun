#include <string.h>

#include "host.h"
#include "xz.h"

static const uint8_t compressed[] = {
    0xfd, 0x37, 0x7a, 0x58, 0x5a, 0x00, 0x00, 0x01, 0x69, 0x22, 0xde, 0x36,
    0x02, 0x00, 0x21, 0x01, 0x16, 0x00, 0x00, 0x00, 0x74, 0x2f, 0xe5, 0xa3,
    0xe0, 0x05, 0x9f, 0x00, 0x17, 0x5d, 0x00, 0x26, 0x19, 0x48, 0x46, 0xb9,
    0x8a, 0xc0, 0x3a, 0x24, 0xef, 0xb8, 0xb2, 0x05, 0xdd, 0x17, 0x42, 0x32,
    0xe9, 0x17, 0x62, 0x97, 0xd9, 0x00, 0x00, 0x00, 0xb4, 0x5d, 0xde, 0x80,
    0x00, 0x01, 0x2f, 0xa0, 0x0b, 0x00, 0x00, 0x00, 0xa9, 0x7b, 0x89, 0x92,
    0x3e, 0x30, 0x0d, 0x8b, 0x02, 0x00, 0x00, 0x00, 0x00, 0x01, 0x59, 0x5a
};

enum { UNCOMPRESSED_SIZE = 8 * 180, BLOCK_CRC_OFFSET = 56 };

static void test_lzma2_decompression(void)
{
    uint8_t output[UNCOMPRESSED_SIZE];
    uint64_t written;
    size_t i;

    assert(xz_decompress_xz(compressed, sizeof(compressed), output, sizeof(output), &written) == 0);
    assert(written == sizeof(output));
    for (i = 0; i < sizeof(output); i += 8)
        assert(memcmp(output + i, "Lebirun\n", 8) == 0);
}

static void test_xz_rejects_bad_crc_and_truncation(void)
{
    uint8_t output[UNCOMPRESSED_SIZE];
    uint8_t corrupt[sizeof(compressed)];
    uint64_t written;

    memcpy(corrupt, compressed, sizeof(corrupt));
    corrupt[BLOCK_CRC_OFFSET] ^= 1;
    written = 1;
    assert(xz_decompress_xz(corrupt, sizeof(corrupt), output, sizeof(output), &written) == -1);
    assert(written == 0);
    assert(xz_decompress_xz(compressed, sizeof(compressed) - 4, output, sizeof(output), &written) == -1);
    assert(written == 0);
}

static void test_xz_rejects_small_output_buffer(void)
{
    uint8_t output[UNCOMPRESSED_SIZE];
    uint64_t written;

    output[sizeof(output) - 1] = 0xff;
    assert(xz_decompress_xz(compressed, sizeof(compressed), output, sizeof(output) - 1, &written) == -1);
    assert(written == 0 && output[sizeof(output) - 1] == 0xff);
}

int main(void)
{
    RUN(test_lzma2_decompression);
    RUN(test_xz_rejects_bad_crc_and_truncation);
    RUN(test_xz_rejects_small_output_buffer);
    return 0;
}
