#include <lebirun/mem_map.h>
#include <lebirun/rng.h>
#include <string.h>
#include "fips202.h"
#include "pqc.h"

#define KEM_Q 3329u
#define KEM_N 256
#define KEM_POLY_BYTES 384
#define KEM_SEED_BYTES 32
#define KEM_NTT_SCALE (KEM_Q - (KEM_Q - 1) / (KEM_N / 2))

typedef uint16_t kem_poly[KEM_N];

typedef struct {
    unsigned int rank;
    unsigned int u_bits;
    unsigned int v_bits;
} kem_params;

static const kem_params kem768 = {3, 10, 4};
static const kem_params kem1024 = {4, 11, 5};

static const uint16_t kem_twiddle[128] = {
    1, 1729, 2580, 3289, 2642, 630, 1897, 848,
    1062, 1919, 193, 797, 2786, 3260, 569, 1746,
    296, 2447, 1339, 1476, 3046, 56, 2240, 1333,
    1426, 2094, 535, 2882, 2393, 2879, 1974, 821,
    289, 331, 3253, 1756, 1197, 2304, 2277, 2055,
    650, 1977, 2513, 632, 2865, 33, 1320, 1915,
    2319, 1435, 807, 452, 1438, 2868, 1534, 2402,
    2647, 2617, 1481, 648, 2474, 3110, 1227, 910,
    17, 2761, 583, 2649, 1637, 723, 2288, 1100,
    1409, 2662, 3281, 233, 756, 2156, 3015, 3050,
    1703, 1651, 2789, 1789, 1847, 952, 1461, 2687,
    939, 2308, 2437, 2388, 733, 2337, 268, 641,
    1584, 2298, 2037, 3220, 375, 2549, 2090, 1645,
    1063, 319, 2773, 757, 2099, 561, 2466, 2594,
    2804, 1092, 403, 1026, 1143, 2150, 2775, 886,
    1722, 1212, 1874, 1029, 2110, 2935, 885, 2154,
};

static uint32_t kem_reduce_once(uint32_t x) {
    uint32_t r;

    r = x - KEM_Q;
    return r + (KEM_Q & (0u - (r >> 31)));
}

static uint32_t kem_quotient(uint32_t x) {
    uint32_t q;
    uint32_t r;

    q = (uint32_t)(((uint64_t)x * (0x100000000ULL / KEM_Q)) >> 32);
    r = x - q * KEM_Q - KEM_Q;
    return q + 1 - (r >> 31);
}

static uint16_t kem_product(uint32_t x, uint32_t y) {
    uint32_t p;

    p = x * y;
    return (uint16_t)(p - kem_quotient(p) * KEM_Q);
}

static void kem_ntt(kem_poly p, int inverse) {
    unsigned int span;
    unsigned int start;
    unsigned int j;
    unsigned int index;
    uint32_t z;
    uint32_t a;
    uint32_t b;

    index = inverse ? 127 : 1;
    for (span = inverse ? 2 : 128; span >= 2 && span <= 128;
         span = inverse ? span * 2 : span / 2) {
        for (start = 0; start < KEM_N; start += 2 * span) {
            z = kem_twiddle[index];
            index = inverse ? index - 1 : index + 1;
            for (j = start; j < start + span; j++) {
                a = p[j];
                b = p[j + span];
                if (inverse) {
                    p[j] = kem_reduce_once(a + b);
                    p[j + span] = kem_product(z, kem_reduce_once(b + KEM_Q - a));
                } else {
                    b = kem_product(z, b);
                    p[j] = kem_reduce_once(a + b);
                    p[j + span] = kem_reduce_once(a + KEM_Q - b);
                }
            }
        }
    }
    if (inverse) {
        for (j = 0; j < KEM_N; j++)
            p[j] = kem_product(p[j], KEM_NTT_SCALE);
    }
}

static void kem_mul_add(kem_poly out, const kem_poly a, const kem_poly b) {
    unsigned int i;
    uint32_t z;
    uint32_t even;
    uint32_t odd;

    for (i = 0; i < KEM_N; i += 2) {
        z = kem_twiddle[64 + i / 4];
        if (i & 2)
            z = KEM_Q - z;
        even = kem_product(a[i], b[i]) + kem_product(z, kem_product(a[i + 1], b[i + 1]));
        odd = kem_product(a[i], b[i + 1]) + kem_product(a[i + 1], b[i]);
        out[i] = kem_reduce_once(out[i] + kem_reduce_once(even));
        out[i + 1] = kem_reduce_once(out[i + 1] + kem_reduce_once(odd));
    }
}

static void kem_sample_matrix(kem_poly out, const uint8_t seed[32],
                              uint8_t column, uint8_t row) {
    fips202_ctx ctx;
    uint8_t indexes[2];
    uint8_t block[SHAKE128_RATE];
    unsigned int count;
    unsigned int i;
    uint16_t a;
    uint16_t b;

    indexes[0] = column;
    indexes[1] = row;
    fips202_init(&ctx, SHAKE128_RATE);
    fips202_absorb(&ctx, seed, 32);
    fips202_absorb(&ctx, indexes, sizeof(indexes));
    fips202_finalize(&ctx, 0x1f);
    count = 0;
    while (count < KEM_N) {
        fips202_squeeze(&ctx, block, sizeof(block));
        for (i = 0; i < sizeof(block) && count < KEM_N; i += 3) {
            a = (uint16_t)(block[i] | ((block[i + 1] & 15u) << 8));
            b = (uint16_t)((block[i + 1] >> 4) | (block[i + 2] << 4));
            if (a < KEM_Q)
                out[count++] = a;
            if (b < KEM_Q && count < KEM_N)
                out[count++] = b;
        }
    }
}

static void kem_add_noise(kem_poly p, const uint8_t seed[32], uint8_t nonce) {
    fips202_ctx ctx;
    uint8_t noise[128];
    unsigned int i;
    unsigned int x;
    unsigned int counts;

    fips202_init(&ctx, SHAKE256_RATE);
    fips202_absorb(&ctx, seed, 32);
    fips202_absorb(&ctx, &nonce, 1);
    fips202_finalize(&ctx, 0x1f);
    fips202_squeeze(&ctx, noise, sizeof(noise));
    for (i = 0; i < KEM_N; i++) {
        x = noise[i >> 1] >> (4 * (i & 1));
        counts = (x & 5u) + ((x >> 1) & 5u);
        p[i] = kem_reduce_once(p[i] + KEM_Q + (counts & 3u) - (counts >> 2));
        p[i] = kem_reduce_once(p[i]);
    }
    pqc_wipe(noise, sizeof(noise));
    pqc_wipe(&ctx, sizeof(ctx));
}

static void kem_decode(kem_poly p, const uint8_t *in, unsigned int width) {
    uint32_t bits;
    uint32_t mask;
    unsigned int used;
    unsigned int i;
    uint32_t value;

    bits = 0;
    used = 0;
    mask = (1u << width) - 1;
    for (i = 0; i < KEM_N; i++) {
        while (used < width) {
            bits |= (uint32_t)*in++ << used;
            used += 8;
        }
        value = bits & mask;
        p[i] = width == 12 ? kem_reduce_once(value) :
                            (value * KEM_Q + (1u << (width - 1))) >> width;
        bits >>= width;
        used -= width;
    }
}

static uint32_t kem_encode(uint8_t *out, const uint8_t *expected,
                            const kem_poly p, unsigned int width) {
    uint32_t bits;
    uint32_t mask;
    uint32_t value;
    uint32_t difference;
    unsigned int used;
    unsigned int i;

    bits = 0;
    used = 0;
    difference = 0;
    mask = (1u << width) - 1;
    for (i = 0; i < KEM_N; i++) {
        value = p[i];
        if (width != 12)
            value = kem_quotient((value << width) + KEM_Q / 2) & mask;
        bits |= value << used;
        used += width;
        while (used >= 8) {
            if (expected)
                difference |= (uint8_t)bits ^ *expected++;
            else
                *out++ = (uint8_t)bits;
            used -= 8;
            bits >>= 8;
        }
    }
    return difference;
}

static int kem_keypair(const kem_params *params, uint8_t *pub, uint8_t *priv) {
    kem_poly *work;
    kem_poly *sample;
    kem_poly *sum;
    uint8_t seed[65];
    uint8_t expanded[64];
    unsigned int i;
    unsigned int j;
    size_t vector_bytes;
    size_t public_bytes;
    size_t work_bytes;

    vector_bytes = params->rank * KEM_POLY_BYTES;
    public_bytes = vector_bytes + KEM_SEED_BYTES;
    work_bytes = (params->rank + 2) * sizeof(*work);
    work = kmalloc(work_bytes);
    if (!work)
        return -1;
    sample = work + params->rank;
    sum = sample + 1;

    rng_fill(seed, sizeof(seed));
    seed[32] = (uint8_t)params->rank;
    fips202_hash(expanded, sizeof(expanded), seed, 33, 72, 0x06);
    for (i = 0; i < params->rank; i++) {
        memset(work[i], 0, sizeof(*work));
        kem_add_noise(work[i], expanded + 32, (uint8_t)i);
        kem_ntt(work[i], 0);
        kem_encode(priv + i * KEM_POLY_BYTES, NULL, work[i], 12);
    }
    for (i = 0; i < params->rank; i++) {
        memset(*sample, 0, sizeof(*sample));
        kem_add_noise(*sample, expanded + 32, (uint8_t)(params->rank + i));
        kem_ntt(*sample, 0);
        memcpy(*sum, *sample, sizeof(*sum));
        for (j = 0; j < params->rank; j++) {
            kem_sample_matrix(*sample, expanded, (uint8_t)j, (uint8_t)i);
            kem_mul_add(*sum, *sample, work[j]);
        }
        kem_encode(pub + i * KEM_POLY_BYTES, NULL, *sum, 12);
    }
    memcpy(pub + vector_bytes, expanded, 32);
    memcpy(priv + vector_bytes, pub, public_bytes);
    fips202_hash(priv + vector_bytes + public_bytes, 32, pub, public_bytes, 136, 0x06);
    memcpy(priv + vector_bytes + public_bytes + 32, seed + 33, 32);
    pqc_wipe(work, work_bytes);
    pqc_wipe(expanded, sizeof(expanded));
    pqc_wipe(seed, sizeof(seed));
    kfree(work);
    return 0;
}

static void kem_decrypt(const kem_params *params, kem_poly *work,
                         uint8_t message[32], const uint8_t *ciphertext,
                         const uint8_t *priv) {
    kem_poly *sum;
    kem_poly *sample;
    unsigned int i;
    unsigned int u_bytes;

    sample = work + params->rank;
    sum = sample + 1;
    u_bytes = 32 * params->u_bits;
    memset(*sum, 0, sizeof(*sum));
    for (i = 0; i < params->rank; i++) {
        kem_decode(work[0], ciphertext + i * u_bytes, params->u_bits);
        kem_ntt(work[0], 0);
        kem_decode(*sample, priv + i * KEM_POLY_BYTES, 12);
        kem_mul_add(*sum, work[0], *sample);
    }
    kem_ntt(*sum, 1);
    kem_decode(*sample, ciphertext + params->rank * u_bytes, params->v_bits);
    for (i = 0; i < KEM_N; i++)
        (*sum)[i] = kem_reduce_once((*sample)[i] + KEM_Q - (*sum)[i]);
    kem_encode(message, NULL, *sum, 1);
}

static uint32_t kem_check_ciphertext(const kem_params *params, kem_poly *work,
                                     const uint8_t *ciphertext, const uint8_t *pub,
                                     const uint8_t message[32], const uint8_t coins[32]) {
    const uint8_t *seed;
    kem_poly *sample;
    kem_poly *sum;
    unsigned int i;
    unsigned int j;
    unsigned int u_bytes;
    uint32_t difference;

    seed = pub + params->rank * KEM_POLY_BYTES;
    sample = work + params->rank;
    sum = sample + 1;
    u_bytes = 32 * params->u_bits;
    difference = 0;
    for (i = 0; i < params->rank; i++) {
        memset(work[i], 0, sizeof(*work));
        kem_add_noise(work[i], coins, (uint8_t)i);
        kem_ntt(work[i], 0);
    }
    for (i = 0; i < params->rank; i++) {
        memset(*sum, 0, sizeof(*sum));
        for (j = 0; j < params->rank; j++) {
            kem_sample_matrix(*sample, seed, (uint8_t)i, (uint8_t)j);
            kem_mul_add(*sum, *sample, work[j]);
        }
        kem_ntt(*sum, 1);
        kem_add_noise(*sum, coins, (uint8_t)(params->rank + i));
        difference |= kem_encode(NULL, ciphertext + i * u_bytes, *sum, params->u_bits);
    }
    memset(*sum, 0, sizeof(*sum));
    for (j = 0; j < params->rank; j++) {
        kem_decode(*sample, pub + j * KEM_POLY_BYTES, 12);
        kem_mul_add(*sum, *sample, work[j]);
    }
    kem_ntt(*sum, 1);
    kem_add_noise(*sum, coins, (uint8_t)(2 * params->rank));
    kem_decode(*sample, message, 1);
    for (i = 0; i < KEM_N; i++)
        (*sum)[i] = kem_reduce_once((*sum)[i] + (*sample)[i]);
    return difference | kem_encode(NULL, ciphertext + params->rank * u_bytes, *sum, params->v_bits);
}

static int kem_decapsulate(const kem_params *params, uint8_t *shared,
                            const uint8_t *ciphertext, const uint8_t *priv) {
    kem_poly *work;
    const uint8_t *pub;
    const uint8_t *pub_hash;
    fips202_ctx ctx;
    uint8_t message_hash[64];
    uint8_t expanded[64];
    uint32_t reject;
    size_t public_bytes;
    size_t ciphertext_bytes;
    size_t work_bytes;
    unsigned int i;

    public_bytes = params->rank * KEM_POLY_BYTES + 32;
    ciphertext_bytes = 32 * (params->rank * params->u_bits + params->v_bits);
    pub = priv + params->rank * KEM_POLY_BYTES;
    pub_hash = pub + public_bytes;
    fips202_hash(message_hash + 32, 32, pub, public_bytes, 136, 0x06);
    if (memcmp(message_hash + 32, pub_hash, 32) != 0)
        return -1;
    work_bytes = (params->rank + 2) * sizeof(*work);
    work = kmalloc(work_bytes);
    if (!work)
        return -1;

    kem_decrypt(params, work, message_hash, ciphertext, priv);
    fips202_hash(expanded, sizeof(expanded), message_hash, sizeof(message_hash), 72, 0x06);
    reject = kem_check_ciphertext(params, work, ciphertext, pub, message_hash, expanded + 32);
    reject = 0u - ((reject | (0u - reject)) >> 31);
    __asm__ volatile("" : "+r"(reject));
    fips202_init(&ctx, SHAKE256_RATE);
    fips202_absorb(&ctx, pub_hash + 32, 32);
    fips202_absorb(&ctx, ciphertext, ciphertext_bytes);
    fips202_finalize(&ctx, 0x1f);
    fips202_squeeze(&ctx, shared, MLKEM_SHARED_SIZE);
    for (i = 0; i < MLKEM_SHARED_SIZE; i++)
        shared[i] ^= (shared[i] ^ expanded[i]) & (uint8_t)~reject;

    pqc_wipe(work, work_bytes);
    pqc_wipe(&ctx, sizeof(ctx));
    pqc_wipe(message_hash, sizeof(message_hash));
    pqc_wipe(expanded, sizeof(expanded));
    kfree(work);
    return 0;
}

int mlkem768_keypair(uint8_t *pub, uint8_t *priv) {
    return kem_keypair(&kem768, pub, priv);
}

int mlkem768_dec(uint8_t *shared, const uint8_t *ciphertext, const uint8_t *priv) {
    return kem_decapsulate(&kem768, shared, ciphertext, priv);
}

int mlkem1024_keypair(uint8_t *pub, uint8_t *priv) {
    return kem_keypair(&kem1024, pub, priv);
}

int mlkem1024_dec(uint8_t *shared, const uint8_t *ciphertext, const uint8_t *priv) {
    return kem_decapsulate(&kem1024, shared, ciphertext, priv);
}
