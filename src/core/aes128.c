/* Compact AES-128 (FIPS-197): key expansion, block encrypt (for tests) and CBC decrypt.
 * Speed isn't critical: a 720p HLS stream is well under 1 MB/s. */
#include "aes128.h"

#include <string.h>

static uint8_t sbox[256], inv_sbox[256];
static int tables_ready;

static uint8_t xtime(uint8_t x) { return (uint8_t)((x << 1) ^ ((x & 0x80) ? 0x1b : 0)); }

static uint8_t gmul(uint8_t a, uint8_t b) {
    uint8_t p = 0;
    while (b) {
        if (b & 1) p ^= a;
        a = xtime(a);
        b >>= 1;
    }
    return p;
}

static void build_tables(void) {
    /* S-box from the multiplicative inverse in GF(2^8) plus the affine transform */
    uint8_t p = 1, q = 1;
    do {
        p = (uint8_t)(p ^ (p << 1) ^ ((p & 0x80) ? 0x1b : 0));   /* p *= 3 */
        q ^= (uint8_t)(q << 1);                                   /* q /= 3 */
        q ^= (uint8_t)(q << 2);
        q ^= (uint8_t)(q << 4);
        if (q & 0x80) q ^= 0x09;
        uint8_t x = (uint8_t)(q ^ (uint8_t)((q << 1) | (q >> 7)) ^ (uint8_t)((q << 2) | (q >> 6)) ^
                              (uint8_t)((q << 3) | (q >> 5)) ^ (uint8_t)((q << 4) | (q >> 4)));
        sbox[p] = x ^ 0x63;
    } while (p != 1);
    sbox[0] = 0x63;
    for (int i = 0; i < 256; i++) inv_sbox[sbox[i]] = (uint8_t)i;
    tables_ready = 1;
}

static void expand_key(uint8_t rk[176], const uint8_t key[16]) {
    if (!tables_ready) build_tables();
    memcpy(rk, key, 16);
    uint8_t rcon = 1;
    for (int i = 16; i < 176; i += 4) {
        uint8_t t[4] = { rk[i - 4], rk[i - 3], rk[i - 2], rk[i - 1] };
        if (i % 16 == 0) {
            uint8_t u = t[0];
            t[0] = (uint8_t)(sbox[t[1]] ^ rcon);
            t[1] = sbox[t[2]];
            t[2] = sbox[t[3]];
            t[3] = sbox[u];
            rcon = xtime(rcon);
        }
        for (int k = 0; k < 4; k++) rk[i + k] = rk[i - 16 + k] ^ t[k];
    }
}

static void add_round_key(uint8_t s[16], const uint8_t *k) { for (int i = 0; i < 16; i++) s[i] ^= k[i]; }

void aes128_encrypt_block(const uint8_t rk[176], const uint8_t in[16], uint8_t out[16]) {
    uint8_t s[16];
    memcpy(s, in, 16);
    add_round_key(s, rk);
    for (int r = 1; r <= 10; r++) {
        uint8_t t[16];
        for (int i = 0; i < 16; i++) t[i] = sbox[s[i]];
        /* shift rows (column-major state) */
        for (int c = 0; c < 4; c++)
            for (int rr = 0; rr < 4; rr++) s[c * 4 + rr] = t[((c + rr) % 4) * 4 + rr];
        if (r != 10)
            for (int c = 0; c < 4; c++) {
                uint8_t *col = s + c * 4, a0 = col[0], a1 = col[1], a2 = col[2], a3 = col[3];
                col[0] = (uint8_t)(gmul(a0, 2) ^ gmul(a1, 3) ^ a2 ^ a3);
                col[1] = (uint8_t)(a0 ^ gmul(a1, 2) ^ gmul(a2, 3) ^ a3);
                col[2] = (uint8_t)(a0 ^ a1 ^ gmul(a2, 2) ^ gmul(a3, 3));
                col[3] = (uint8_t)(gmul(a0, 3) ^ a1 ^ a2 ^ gmul(a3, 2));
            }
        add_round_key(s, rk + r * 16);
    }
    memcpy(out, s, 16);
}

static void decrypt_block(const uint8_t rk[176], uint8_t s[16]) {
    add_round_key(s, rk + 160);
    for (int r = 9; r >= 0; r--) {
        uint8_t t[16];
        /* inverse shift rows, inverse sub bytes */
        for (int c = 0; c < 4; c++)
            for (int rr = 0; rr < 4; rr++) t[((c + rr) % 4) * 4 + rr] = s[c * 4 + rr];
        for (int i = 0; i < 16; i++) s[i] = inv_sbox[t[i]];
        add_round_key(s, rk + r * 16);
        if (r)
            for (int c = 0; c < 4; c++) {
                uint8_t *col = s + c * 4, a0 = col[0], a1 = col[1], a2 = col[2], a3 = col[3];
                col[0] = (uint8_t)(gmul(a0, 14) ^ gmul(a1, 11) ^ gmul(a2, 13) ^ gmul(a3, 9));
                col[1] = (uint8_t)(gmul(a0, 9) ^ gmul(a1, 14) ^ gmul(a2, 11) ^ gmul(a3, 13));
                col[2] = (uint8_t)(gmul(a0, 13) ^ gmul(a1, 9) ^ gmul(a2, 14) ^ gmul(a3, 11));
                col[3] = (uint8_t)(gmul(a0, 11) ^ gmul(a1, 13) ^ gmul(a2, 9) ^ gmul(a3, 14));
            }
    }
}

void aes128_cbc_init(Aes128Cbc *c, const uint8_t key[16], const uint8_t iv[16]) {
    expand_key(c->rk, key);
    memcpy(c->iv, iv, 16);
}

void aes128_cbc_decrypt(Aes128Cbc *c, uint8_t *buf, size_t len) {
    uint8_t prev[16], cur[16];
    memcpy(prev, c->iv, 16);
    for (size_t o = 0; o + 16 <= len; o += 16) {
        memcpy(cur, buf + o, 16);
        decrypt_block(c->rk, buf + o);
        for (int i = 0; i < 16; i++) buf[o + i] ^= prev[i];
        memcpy(prev, cur, 16);
    }
    memcpy(c->iv, prev, 16);
}
