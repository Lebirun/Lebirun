#ifndef LEBTLS_FIPS202_H
#define LEBTLS_FIPS202_H

#include <stddef.h>
#include <stdint.h>

#define SHAKE128_RATE 168
#define SHAKE256_RATE 136

typedef struct {
    uint64_t lanes[25];
    size_t rate;
    size_t offset;
} fips202_ctx;

void fips202_init(fips202_ctx *ctx, size_t rate);
void fips202_absorb(fips202_ctx *ctx, const uint8_t *in, size_t len);
void fips202_finalize(fips202_ctx *ctx, uint8_t domain);
void fips202_squeeze(fips202_ctx *ctx, uint8_t *out, size_t len);
void fips202_hash(uint8_t *out, size_t out_len, const uint8_t *in, size_t len,
                   size_t rate, uint8_t domain);
void pqc_wipe(void *ptr, size_t len);

#endif
