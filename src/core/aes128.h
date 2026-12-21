#ifndef NUVIO_AES128_H
#define NUVIO_AES128_H

/* AES-128 decryption in CBC mode, for HLS segments encrypted with METHOD=AES-128. */
#include <stddef.h>
#include <stdint.h>

typedef struct {
    uint8_t rk[176];   /* expanded key */
    uint8_t iv[16];    /* chains across calls */
} Aes128Cbc;

void aes128_cbc_init(Aes128Cbc *c, const uint8_t key[16], const uint8_t iv[16]);
/* len must be a multiple of 16; decrypts in place */
void aes128_cbc_decrypt(Aes128Cbc *c, uint8_t *buf, size_t len);
void aes128_encrypt_block(const uint8_t rk[176], const uint8_t in[16], uint8_t out[16]);   /* for tests */

#endif
