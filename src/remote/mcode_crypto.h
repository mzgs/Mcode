#ifndef MCODE_CRYPTO_H
#define MCODE_CRYPTO_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

enum {
    MCODE_KEY_BYTES = 32,
    MCODE_NONCE_BYTES = 12,
    MCODE_TAG_BYTES = 16,
    MCODE_HASH_BYTES = 32,
    MCODE_RELAY_KEY_STR_LEN = 68, /* "mcr_" + 64 lowercase hex chars */
};

/* Fill `out` with `len` cryptographically secure random bytes from the OS CSPRNG. */
bool mcode_random_bytes(uint8_t *out, size_t len);

/* Constant-time byte comparison. */
bool mcode_ct_equal(const void *a, const void *b, size_t len);

/* Standard SHA-256 (FIPS 180-4) and HMAC-SHA256 (RFC 2104 / RFC 4231). */
void mcode_sha256(const void *data, size_t len, uint8_t out[MCODE_HASH_BYTES]);
void mcode_hmac_sha256(const void *key, size_t key_len,
                       const void *data, size_t data_len,
                       uint8_t out[MCODE_HASH_BYTES]);

/* RFC 7539 ChaCha20-Poly1305 AEAD encryption and authenticated decryption.
 * `cipher_out` may alias `plain` (and `plain_out` may alias `cipher`). */
void mcode_aead_encrypt(const uint8_t key[MCODE_KEY_BYTES],
                        const uint8_t nonce[MCODE_NONCE_BYTES],
                        const void *aad, size_t aad_len,
                        const void *plain, size_t plain_len,
                        uint8_t *cipher_out,
                        uint8_t tag_out[MCODE_TAG_BYTES]);

bool mcode_aead_decrypt(const uint8_t key[MCODE_KEY_BYTES],
                        const uint8_t nonce[MCODE_NONCE_BYTES],
                        const void *aad, size_t aad_len,
                        const void *cipher, size_t cipher_len,
                        const uint8_t tag[MCODE_TAG_BYTES],
                        uint8_t *plain_out);

/* Generate a fresh 256-bit relay auth key formatted as "mcr_<64 hex chars>". */
bool mcode_relay_gen_key(char *out, size_t cap);

/* Derive a 32-byte master key from an auth key string (returns false if blank). */
bool mcode_relay_derive_master_key(const char *key_str, uint8_t out[MCODE_KEY_BYTES]);

#endif /* MCODE_CRYPTO_H */
