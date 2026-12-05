#include "fips202.h"
#include <string.h>

static const uint64_t round_constants[24] = {
    0x0000000000000001ULL, 0x0000000000008082ULL, 0x800000000000808AULL,
    0x8000000080008000ULL, 0x000000000000808BULL, 0x0000000080000001ULL,
    0x8000000080008081ULL, 0x8000000000008009ULL, 0x000000000000008AULL,
    0x0000000000000088ULL, 0x0000000080008009ULL, 0x000000008000000AULL,
    0x000000008000808BULL, 0x800000000000008BULL, 0x8000000000008089ULL,
    0x8000000000008003ULL, 0x8000000000008002ULL, 0x8000000000000080ULL,
    0x000000000000800AULL, 0x800000008000000AULL, 0x8000000080008081ULL,
    0x8000000000008080ULL, 0x0000000080000001ULL, 0x8000000080008008ULL
};

static const uint8_t rotation[24] = {
    1, 3, 6, 10, 15, 21, 28, 36, 45, 55, 2, 14,
    27, 41, 56, 8, 25, 43, 62, 18, 39, 61, 20, 44
};

static const uint8_t permutation[24] = {
    10, 7, 11, 17, 18, 3, 5, 16, 8, 21, 24, 4,
    15, 23, 19, 13, 12, 2, 20, 14, 22, 9, 6, 1
};

void pqc_wipe(void *ptr, size_t len) {
    volatile uint8_t *bytes;

    bytes = ptr;
    while (len--)
        *bytes++ = 0;
}

static void keccak_f1600(uint64_t a[25]) {
    uint64_t row[5];
    uint64_t lane;
    uint64_t next;
    unsigned int round;
    unsigned int i;
    unsigned int j;
    unsigned int dst;
    unsigned int shift;

    for (round = 0; round < 24; round++) {
        for (i = 0; i < 5; i++)
            row[i] = a[i] ^ a[i + 5] ^ a[i + 10] ^ a[i + 15] ^ a[i + 20];
        for (i = 0; i < 5; i++) {
            lane = row[(i + 1) % 5];
            lane = row[(i + 4) % 5] ^ ((lane << 1) | (lane >> 63));
            for (j = i; j < 25; j += 5)
                a[j] ^= lane;
        }
        lane = a[1];
        for (i = 0; i < 24; i++) {
            dst = permutation[i];
            shift = rotation[i];
            next = a[dst];
            a[dst] = (lane << shift) | (lane >> (64 - shift));
            lane = next;
        }
        for (i = 0; i < 25; i += 5) {
            for (j = 0; j < 5; j++)
                row[j] = a[i + j];
            for (j = 0; j < 5; j++)
                a[i + j] = row[j] ^ (~row[(j + 1) % 5] & row[(j + 2) % 5]);
        }
        a[0] ^= round_constants[round];
    }
    pqc_wipe(row, sizeof(row));
}

void fips202_init(fips202_ctx *ctx, size_t rate) {
    memset(ctx->lanes, 0, sizeof(ctx->lanes));
    ctx->rate = rate;
    ctx->offset = 0;
}

void fips202_absorb(fips202_ctx *ctx, const uint8_t *in, size_t len) {
    uint8_t *bytes;

    bytes = (uint8_t *)ctx->lanes;
    while (len--) {
        bytes[ctx->offset++] ^= *in++;
        if (ctx->offset == ctx->rate) {
            keccak_f1600(ctx->lanes);
            ctx->offset = 0;
        }
    }
}

void fips202_finalize(fips202_ctx *ctx, uint8_t domain) {
    uint8_t *bytes;

    bytes = (uint8_t *)ctx->lanes;
    bytes[ctx->offset] ^= domain;
    bytes[ctx->rate - 1] ^= 0x80;
    ctx->offset = ctx->rate;
}

void fips202_squeeze(fips202_ctx *ctx, uint8_t *out, size_t len) {
    size_t take;

    while (len) {
        if (ctx->offset == ctx->rate) {
            keccak_f1600(ctx->lanes);
            ctx->offset = 0;
        }
        take = ctx->rate - ctx->offset;
        if (take > len)
            take = len;
        memcpy(out, (const uint8_t *)ctx->lanes + ctx->offset, take);
        ctx->offset += take;
        out += take;
        len -= take;
    }
}

void fips202_hash(uint8_t *out, size_t out_len, const uint8_t *in, size_t len,
                   size_t rate, uint8_t domain) {
    fips202_ctx ctx;

    fips202_init(&ctx, rate);
    fips202_absorb(&ctx, in, len);
    fips202_finalize(&ctx, domain);
    fips202_squeeze(&ctx, out, out_len);
    pqc_wipe(&ctx, sizeof(ctx));
}
