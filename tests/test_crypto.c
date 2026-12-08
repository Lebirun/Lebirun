#include <stdlib.h>
#include <string.h>

#include <lebirun/crypto.h>

#include "host.h"

static void check_digest(const char *test, const uint8_t *digest, size_t size,
                         const char *expected)
{
    const char hex[] = "0123456789abcdef";
    char actual[2 * CRYPTO_SHA512_DIGEST_SIZE + 1];
    size_t i;

    for (i = 0; i < size; i++) {
        actual[2 * i] = hex[digest[i] >> 4];
        actual[2 * i + 1] = hex[digest[i] & 15];
    }
    actual[2 * size] = '\0';
    if (strcmp(actual, expected) != 0) {
        fprintf(stderr, "%s failed\nExpected %s\nGot      %s\n", test, expected, actual);
        exit(EXIT_FAILURE);
    }
}

static void test_sha(void)
{
    const uint8_t abc[] = "abc";
    uint8_t data[248];
    uint8_t digest[CRYPTO_SHA512_DIGEST_SIZE];
    sha256_ctx_t sha256;
    sha512_ctx_t sha512;

    sha256_hash(abc, sizeof(abc) - 1, digest);
    check_digest("SHA-256 of abc", digest, CRYPTO_SHA256_DIGEST_SIZE,
                 "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad");
    sha384_hash(abc, sizeof(abc) - 1, digest);
    check_digest("SHA-384 of abc", digest, 48,
                 "cb00753f45a35e8bb5a03d699ac65007272c32ab0eded1631a8b605a43ff5bed"
                 "8086072ba1e7cc2358baeca134c825a7");
    sha512_hash(abc, sizeof(abc) - 1, digest);
    check_digest("SHA-512 of abc", digest, CRYPTO_SHA512_DIGEST_SIZE,
                 "ddaf35a193617abacc417349ae20413112e6fa4e89a97ea20a9eeee64b55d39a"
                 "2192992a274fc1a836ba3c23a3feebbd454d4423643ce80e2a9ac94fa54ca49f");

    memset(data, 'a', sizeof(data));
    sha256_init(&sha256);
    sha256_update(&sha256, data, 63);
    sha256_update(&sha256, data + 63, sizeof(data) - 63);
    sha256_final(&sha256, digest);
    check_digest("SHA-256 across blocks", digest, CRYPTO_SHA256_DIGEST_SIZE,
                 "fdff3ab023a901d4e6d47d39905cc6a4d394b9297d2605ac17efbf10da969fd2");

    sha512_init(&sha512);
    sha512_update(&sha512, data, 127);
    sha512_update(&sha512, data + 127, sizeof(data) - 127);
    sha512_final(&sha512, digest);
    check_digest("SHA-512 across blocks", digest, CRYPTO_SHA512_DIGEST_SIZE,
                 "985b395db314fa361eb647363f439b8e7e2cca7b138ce83f3e70a896e31a4f8b"
                 "6a0248989fcd65f092b0ab61511605ac9dcbe20aa51d78c0200d29e21ce0ecfb");
}

static void test_hmac(void)
{
    const uint8_t short_data[] = "Hi There";
    const uint8_t long_data[] = "Test Using Larger Than Block-Size Key - Hash Key First";
    uint8_t short_key[20];
    uint8_t long_key[131];
    uint8_t digest[CRYPTO_SHA512_DIGEST_SIZE];

    memset(short_key, 0x0b, sizeof(short_key));
    hmac_sha256(short_key, sizeof(short_key), short_data, sizeof(short_data) - 1, digest);
    check_digest("HMAC-SHA-256 with short key", digest, CRYPTO_SHA256_DIGEST_SIZE,
                 "b0344c61d8db38535ca8afceaf0bf12b881dc200c9833da726e9376c2e32cff7");
    hmac_sha512(short_key, sizeof(short_key), short_data, sizeof(short_data) - 1, digest);
    check_digest("HMAC-SHA-512 with short key", digest, CRYPTO_SHA512_DIGEST_SIZE,
                 "87aa7cdea5ef619d4ff0b4241a1d6cb02379f4e2ce4ec2787ad0b30545e17cde"
                 "daa833b7d6b8a702038b274eaea3f4e4be9d914eeb61f1702e696c203a126854");

    memset(long_key, 0xaa, sizeof(long_key));
    hmac_sha256(long_key, sizeof(long_key), long_data, sizeof(long_data) - 1, digest);
    check_digest("HMAC-SHA-256 with long key", digest, CRYPTO_SHA256_DIGEST_SIZE,
                 "60e431591ee0b67f0d8a26aacbf5b77f8e0bc6213728c5140546040f0ee37f54");
    hmac_sha512(long_key, sizeof(long_key), long_data, sizeof(long_data) - 1, digest);
    check_digest("HMAC-SHA-512 with long key", digest, CRYPTO_SHA512_DIGEST_SIZE,
                 "80b24263c7c1a3ebb71493c1dd7be8b49b46d1f41b4aeec1121b013783f8f3526"
                 "b56d037e05f2598bd0fd2215d6a1e5295e64f73f63f0aec8b915a985d786598");
}

static void test_compare(void)
{
    const uint8_t left[] = {0, 1, 2};
    const uint8_t same[] = {0, 1, 2};
    const uint8_t different[] = {0, 1, 3};

    assert(crypto_constant_compare(left, same, sizeof(left)) == 0);
    assert(crypto_constant_compare(left, different, sizeof(left)) == -1);
    assert(crypto_constant_compare(left, different, 0) == 0);
}

int main(void)
{
    RUN(test_sha);
    RUN(test_hmac);
    RUN(test_compare);
    return 0;
}
