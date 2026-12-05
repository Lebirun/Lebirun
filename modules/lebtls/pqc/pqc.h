#ifndef LEBTLS_PQC_H
#define LEBTLS_PQC_H

#include <stddef.h>
#include <stdint.h>

#define MLKEM768_PUBLIC_KEY_SIZE 1184
#define MLKEM768_SECRET_KEY_SIZE 2400
#define MLKEM768_CIPHERTEXT_SIZE 1088
#define MLKEM1024_PUBLIC_KEY_SIZE 1568
#define MLKEM1024_SECRET_KEY_SIZE 3168
#define MLKEM1024_CIPHERTEXT_SIZE 1568
#define MLKEM_SHARED_SIZE 32
#define MLDSA87_PUBLIC_KEY_SIZE 2592
#define MLDSA87_SIGNATURE_SIZE 4627

int mlkem768_keypair(uint8_t *pub, uint8_t *priv);
int mlkem768_dec(uint8_t *shared, const uint8_t *ciphertext, const uint8_t *priv);
int mlkem1024_keypair(uint8_t *pub, uint8_t *priv);
int mlkem1024_dec(uint8_t *shared, const uint8_t *ciphertext, const uint8_t *priv);
int mldsa87_verify(const uint8_t *pub, const uint8_t *msg, size_t len,
                   const uint8_t *sig, size_t sig_len);

#endif
