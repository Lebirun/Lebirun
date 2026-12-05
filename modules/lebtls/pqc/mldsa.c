#include <lebirun/mem_map.h>
#include <string.h>
#include "fips202.h"
#include "pqc.h"

#define DSA_Q 8380417u
#define DSA_N 256
#define DSA_ROWS 8
#define DSA_COLUMNS 7
#define DSA_CHALLENGE_BYTES 64
#define DSA_CHALLENGE_WEIGHT 60
#define DSA_HINT_LIMIT 75
#define DSA_T1_BYTES 320
#define DSA_Z_BYTES 640
#define DSA_GAMMA1 (1u << 19)
#define DSA_GAMMA2 ((DSA_Q - 1) / 32)
#define DSA_BETA 120u
#define DSA_NTT_SCALE (DSA_Q - (DSA_Q - 1) / DSA_N)

_Static_assert(32 + DSA_ROWS * DSA_T1_BYTES == MLDSA87_PUBLIC_KEY_SIZE, "ML-DSA-87 public key size");
_Static_assert(DSA_CHALLENGE_BYTES + DSA_COLUMNS * DSA_Z_BYTES + DSA_HINT_LIMIT + DSA_ROWS ==
               MLDSA87_SIGNATURE_SIZE, "ML-DSA-87 signature size");

typedef uint32_t dsa_poly[DSA_N];

typedef struct {
    dsa_poly z[DSA_COLUMNS];
    dsa_poly challenge;
    dsa_poly sum;
    dsa_poly sample;
} dsa_workspace;

static const uint32_t dsa_twiddle[256] = {
    1, 4808194, 3765607, 3761513, 5178923, 5496691, 5234739, 5178987,
    7778734, 3542485, 2682288, 2129892, 3764867, 7375178, 557458, 7159240,
    5010068, 4317364, 2663378, 6705802, 4855975, 7946292, 676590, 7044481,
    5152541, 1714295, 2453983, 1460718, 7737789, 4795319, 2815639, 2283733,
    3602218, 3182878, 2740543, 4793971, 5269599, 2101410, 3704823, 1159875,
    394148, 928749, 1095468, 4874037, 2071829, 4361428, 3241972, 2156050,
    3415069, 1759347, 7562881, 4805951, 3756790, 6444618, 6663429, 4430364,
    5483103, 3192354, 556856, 3870317, 2917338, 1853806, 3345963, 1858416,
    3073009, 1277625, 5744944, 3852015, 4183372, 5157610, 5258977, 8106357,
    2508980, 2028118, 1937570, 4564692, 2811291, 5396636, 7270901, 4158088,
    1528066, 482649, 1148858, 5418153, 7814814, 169688, 2462444, 5046034,
    4213992, 4892034, 1987814, 5183169, 1736313, 235407, 5130263, 3258457,
    5801164, 1787943, 5989328, 6125690, 3482206, 4197502, 7080401, 6018354,
    7062739, 2461387, 3035980, 621164, 3901472, 7153756, 2925816, 3374250,
    1356448, 5604662, 2683270, 5601629, 4912752, 2312838, 7727142, 7921254,
    348812, 8052569, 1011223, 6026202, 4561790, 6458164, 6143691, 1744507,
    1753, 6444997, 5720892, 6924527, 2660408, 6600190, 8321269, 2772600,
    1182243, 87208, 636927, 4415111, 4423672, 6084020, 5095502, 4663471,
    8352605, 822541, 1009365, 5926272, 6400920, 1596822, 4423473, 4620952,
    6695264, 4969849, 2678278, 4611469, 4829411, 635956, 8129971, 5925040,
    4234153, 6607829, 2192938, 6653329, 2387513, 4768667, 8111961, 5199961,
    3747250, 2296099, 1239911, 4541938, 3195676, 2642980, 1254190, 8368000,
    2998219, 141835, 8291116, 2513018, 7025525, 613238, 7070156, 6161950,
    7921677, 6458423, 4040196, 4908348, 2039144, 6500539, 7561656, 6201452,
    6757063, 2105286, 6006015, 6346610, 586241, 7200804, 527981, 5637006,
    6903432, 1994046, 2491325, 6987258, 507927, 7192532, 7655613, 6545891,
    5346675, 8041997, 2647994, 3009748, 5767564, 4148469, 749577, 4357667,
    3980599, 2569011, 6764887, 1723229, 1665318, 2028038, 1163598, 5011144,
    3994671, 8368538, 7009900, 3020393, 3363542, 214880, 545376, 7609976,
    3105558, 7277073, 508145, 7826699, 860144, 3430436, 140244, 6866265,
    6195333, 3123762, 2358373, 6187330, 5365997, 6663603, 2926054, 7987710,
    8077412, 3531229, 4405932, 4606686, 1900052, 7598542, 1054478, 7648983,
};

static uint32_t dsa_reduce_once(uint32_t x) {
    return x >= DSA_Q ? x - DSA_Q : x;
}

static uint32_t dsa_product(uint32_t a, uint32_t b) {
    return (uint32_t)(((uint64_t)a * b) % DSA_Q);
}

static void dsa_ntt(dsa_poly p, int inverse) {
    unsigned int span;
    unsigned int start;
    unsigned int j;
    unsigned int index;
    uint32_t z;
    uint32_t a;
    uint32_t b;

    index = inverse ? 255 : 1;
    for (span = inverse ? 1 : 128; span && span <= 128;
         span = inverse ? span * 2 : span / 2) {
        for (start = 0; start < DSA_N; start += 2 * span) {
            z = dsa_twiddle[index];
            index = inverse ? index - 1 : index + 1;
            for (j = start; j < start + span; j++) {
                a = p[j];
                b = p[j + span];
                if (inverse) {
                    p[j] = dsa_reduce_once(a + b);
                    p[j + span] = dsa_product(z, dsa_reduce_once(b + DSA_Q - a));
                } else {
                    b = dsa_product(z, b);
                    p[j] = dsa_reduce_once(a + b);
                    p[j + span] = dsa_reduce_once(a + DSA_Q - b);
                }
            }
        }
    }
    if (inverse) {
        for (j = 0; j < DSA_N; j++)
            p[j] = dsa_product(p[j], DSA_NTT_SCALE);
    }
}

static int dsa_decode(dsa_poly p, const uint8_t *in, unsigned int width) {
    uint32_t bits;
    uint32_t mask;
    uint32_t value;
    unsigned int used;
    unsigned int i;

    bits = 0;
    used = 0;
    mask = (1u << width) - 1;
    for (i = 0; i < DSA_N; i++) {
        while (used < width) {
            bits |= (uint32_t)*in++ << used;
            used += 8;
        }
        value = bits & mask;
        if (width == 20) {
            if (value <= DSA_BETA || value >= 2 * DSA_GAMMA1 - DSA_BETA)
                return -1;
            p[i] = dsa_reduce_once(DSA_Q + DSA_GAMMA1 - value);
        } else {
            p[i] = value << 13;
        }
        bits >>= width;
        used -= width;
    }
    return 0;
}

static int dsa_hints_valid(const uint8_t *hints) {
    unsigned int row;
    unsigned int start;
    unsigned int end;
    unsigned int i;

    start = 0;
    for (row = 0; row < DSA_ROWS; row++) {
        end = hints[DSA_HINT_LIMIT + row];
        if (end < start || end > DSA_HINT_LIMIT)
            return 0;
        for (i = start + 1; i < end; i++) {
            if (hints[i - 1] >= hints[i])
                return 0;
        }
        start = end;
    }
    for (i = start; i < DSA_HINT_LIMIT; i++) {
        if (hints[i] != 0)
            return 0;
    }
    return 1;
}

static void dsa_sample_challenge(dsa_poly p, const uint8_t *digest) {
    fips202_ctx ctx;
    uint8_t signs[8];
    uint8_t index;
    unsigned int i;
    unsigned int sign;

    memset(p, 0, sizeof(dsa_poly));
    fips202_init(&ctx, SHAKE256_RATE);
    fips202_absorb(&ctx, digest, DSA_CHALLENGE_BYTES);
    fips202_finalize(&ctx, 0x1f);
    fips202_squeeze(&ctx, signs, sizeof(signs));
    for (i = DSA_N - DSA_CHALLENGE_WEIGHT; i < DSA_N; i++) {
        do {
            fips202_squeeze(&ctx, &index, 1);
        } while (index > i);
        p[i] = p[index];
        sign = i - (DSA_N - DSA_CHALLENGE_WEIGHT);
        p[index] = (signs[sign / 8] & (1u << (sign % 8))) ? DSA_Q - 1 : 1;
    }
}

static void dsa_sample_matrix(dsa_poly p, const uint8_t seed[32],
                              uint8_t column, uint8_t row) {
    fips202_ctx ctx;
    uint8_t indexes[2];
    uint8_t block[SHAKE128_RATE];
    uint32_t value;
    unsigned int count;
    unsigned int i;

    indexes[0] = column;
    indexes[1] = row;
    fips202_init(&ctx, SHAKE128_RATE);
    fips202_absorb(&ctx, seed, 32);
    fips202_absorb(&ctx, indexes, sizeof(indexes));
    fips202_finalize(&ctx, 0x1f);
    count = 0;
    while (count < DSA_N) {
        fips202_squeeze(&ctx, block, sizeof(block));
        for (i = 0; i < sizeof(block) && count < DSA_N; i += 3) {
            value = (uint32_t)block[i] | ((uint32_t)block[i + 1] << 8) |
                    ((uint32_t)(block[i + 2] & 127u) << 16);
            if (value < DSA_Q)
                p[count++] = value;
        }
    }
}

static void dsa_pack_commitment(uint8_t packed[DSA_N / 2], const dsa_poly p,
                                const uint8_t *hints, unsigned int count) {
    unsigned int i;
    unsigned int next;
    uint32_t high;

    next = 0;
    for (i = 0; i < DSA_N; i++) {
        high = (p[i] + DSA_GAMMA2 - 1) / (2 * DSA_GAMMA2);
        if (next < count && hints[next] == i) {
            if (p[i] > high * (2 * DSA_GAMMA2))
                high++;
            else
                high--;
            next++;
        }
        high &= 15;
        if (i & 1)
            packed[i / 2] |= (uint8_t)(high << 4);
        else
            packed[i / 2] = (uint8_t)high;
    }
}

int mldsa87_verify(const uint8_t *pub, const uint8_t *msg, size_t len,
                   const uint8_t *sig, size_t sig_len) {
    static const uint8_t domain[2] = {0, 0};
    const uint8_t *hints;
    dsa_workspace *work;
    fips202_ctx transcript;
    uint8_t digest[DSA_CHALLENGE_BYTES];
    uint8_t packed[DSA_N / 2];
    unsigned int row;
    unsigned int col;
    unsigned int i;
    unsigned int start;
    unsigned int end;
    int rc;

    if (sig_len != MLDSA87_SIGNATURE_SIZE)
        return -1;
    hints = sig + DSA_CHALLENGE_BYTES + DSA_COLUMNS * DSA_Z_BYTES;
    if (!dsa_hints_valid(hints))
        return -1;
    work = kmalloc(sizeof(*work));
    if (!work)
        return -1;
    rc = -1;
    for (col = 0; col < DSA_COLUMNS; col++) {
        if (dsa_decode(work->z[col], sig + DSA_CHALLENGE_BYTES + col * DSA_Z_BYTES, 20) < 0)
            goto out;
        dsa_ntt(work->z[col], 0);
    }

    fips202_hash(digest, sizeof(digest), pub, MLDSA87_PUBLIC_KEY_SIZE, SHAKE256_RATE, 0x1f);
    fips202_init(&transcript, SHAKE256_RATE);
    fips202_absorb(&transcript, digest, sizeof(digest));
    fips202_absorb(&transcript, domain, sizeof(domain));
    fips202_absorb(&transcript, msg, len);
    fips202_finalize(&transcript, 0x1f);
    fips202_squeeze(&transcript, digest, sizeof(digest));
    fips202_init(&transcript, SHAKE256_RATE);
    fips202_absorb(&transcript, digest, sizeof(digest));

    dsa_sample_challenge(work->challenge, sig);
    dsa_ntt(work->challenge, 0);
    start = 0;
    for (row = 0; row < DSA_ROWS; row++) {
        dsa_decode(work->sum, pub + 32 + row * DSA_T1_BYTES, 10);
        dsa_ntt(work->sum, 0);
        for (i = 0; i < DSA_N; i++)
            work->sum[i] = dsa_reduce_once(DSA_Q - dsa_product(work->sum[i], work->challenge[i]));
        for (col = 0; col < DSA_COLUMNS; col++) {
            dsa_sample_matrix(work->sample, pub, (uint8_t)col, (uint8_t)row);
            for (i = 0; i < DSA_N; i++)
                work->sum[i] = dsa_reduce_once(work->sum[i] + dsa_product(work->sample[i], work->z[col][i]));
        }
        dsa_ntt(work->sum, 1);
        end = hints[DSA_HINT_LIMIT + row];
        dsa_pack_commitment(packed, work->sum, hints + start, end - start);
        fips202_absorb(&transcript, packed, sizeof(packed));
        start = end;
    }
    fips202_finalize(&transcript, 0x1f);
    fips202_squeeze(&transcript, digest, sizeof(digest));
    if (memcmp(sig, digest, sizeof(digest)) == 0)
        rc = 0;

out:
    kfree(work);
    return rc;
}
