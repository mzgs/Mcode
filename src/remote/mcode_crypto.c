#if !defined(_WIN32) && !defined(__APPLE__) && !defined(_POSIX_C_SOURCE)
#define _POSIX_C_SOURCE 200809L
#endif

#include "mcode_crypto.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <bcrypt.h>
#elif defined(__APPLE__)
#include <stdlib.h>
#else
#include <errno.h>
#include <fcntl.h>
#include <unistd.h>
#if defined(__linux__)
#include <sys/random.h>
#endif
#endif

static void secure_zero(void *ptr, size_t len) {
    volatile uint8_t *p = (volatile uint8_t *)ptr;
    while (len--) *p++ = 0;
}

bool mcode_random_bytes(uint8_t *out, size_t len) {
    if (!out && len > 0) return false;
    if (len == 0) return true;
#ifdef _WIN32
    return BCryptGenRandom(NULL, out, (ULONG)len, BCRYPT_USE_SYSTEM_PREFERRED_RNG) == 0;
#elif defined(__APPLE__)
    arc4random_buf(out, len);
    return true;
#else
    size_t got = 0;
#if defined(__linux__)
    while (got < len) {
        ssize_t n = getrandom(out + got, len - got, 0);
        if (n > 0) {
            got += (size_t)n;
            continue;
        }
        if (n < 0 && errno == EINTR) continue;
        break;
    }
    if (got == len) return true;
#endif
    int fd = open("/dev/urandom", O_RDONLY);
    if (fd < 0) return false;
    while (got < len) {
        ssize_t n = read(fd, out + got, len - got);
        if (n > 0) {
            got += (size_t)n;
        } else if (n < 0 && errno == EINTR) {
            continue;
        } else {
            close(fd);
            return false;
        }
    }
    close(fd);
    return true;
#endif
}

bool mcode_ct_equal(const void *a, const void *b, size_t len) {
    const uint8_t *pa = (const uint8_t *)a;
    const uint8_t *pb = (const uint8_t *)b;
    uint8_t diff = 0;
    for (size_t i = 0; i < len; ++i) {
        diff |= (uint8_t)(pa[i] ^ pb[i]);
    }
    return diff == 0;
}

/* =========================================================================
 * SHA-256 (FIPS 180-4) & HMAC-SHA256
 * ========================================================================= */

static inline uint32_t rotr32(uint32_t x, unsigned n) {
    return (x >> n) | (x << (32u - n));
}

static inline uint32_t rotl32(uint32_t x, unsigned n) {
    return (x << n) | (x >> (32u - n));
}

static inline uint32_t load_be32(const uint8_t *p) {
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
           ((uint32_t)p[2] << 8)  |  (uint32_t)p[3];
}

static inline void store_be32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)(v >> 24);
    p[1] = (uint8_t)(v >> 16);
    p[2] = (uint8_t)(v >> 8);
    p[3] = (uint8_t)(v);
}

static inline uint32_t load_le32(const uint8_t *p) {
    return  (uint32_t)p[0]        | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static inline void store_le32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)(v);
    p[1] = (uint8_t)(v >> 8);
    p[2] = (uint8_t)(v >> 16);
    p[3] = (uint8_t)(v >> 24);
}

static inline void store_le64(uint8_t *p, uint64_t v) {
    for (int i = 0; i < 8; ++i) p[i] = (uint8_t)(v >> (8 * i));
}

static const uint32_t k_sha256[64] = {
    0x428a2f98u, 0x71374491u, 0xb5c0fbcfu, 0xe9b5dba5u,
    0x3956c25bu, 0x59f111f1u, 0x923f82a4u, 0xab1c5ed5u,
    0xd807aa98u, 0x12835b01u, 0x243185beu, 0x550c7dc3u,
    0x72be5d74u, 0x80deb1feu, 0x9bdc06a7u, 0xc19bf174u,
    0xe49b69c1u, 0xefbe4786u, 0x0fc19dc6u, 0x240ca1ccu,
    0x2de92c6fu, 0x4a7484aau, 0x5cb0a9dcu, 0x76f988dau,
    0x983e5152u, 0xa831c66du, 0xb00327c8u, 0xbf597fc7u,
    0xc6e00bf3u, 0xd5a79147u, 0x06ca6351u, 0x14292967u,
    0x27b70a85u, 0x2e1b2138u, 0x4d2c6dfcu, 0x53380d13u,
    0x650a7354u, 0x766a0abbu, 0x81c2c92eu, 0x92722c85u,
    0xa2bfe8a1u, 0xa81a664bu, 0xc24b8b70u, 0xc76c51a3u,
    0xd192e819u, 0xd6990624u, 0xf40e3585u, 0x106aa070u,
    0x19a4c116u, 0x1e376c08u, 0x2748774cu, 0x34b0bcb5u,
    0x391c0cb3u, 0x4ed8aa4au, 0x5b9cca4fu, 0x682e6ff3u,
    0x748f82eeu, 0x78a5636fu, 0x84c87814u, 0x8cc70208u,
    0x90befffau, 0xa4506cebu, 0xbef9a3f7u, 0xc67178f2u,
};

typedef struct {
    uint32_t state[8];
    uint64_t total_bits;
    uint8_t buf[64];
    size_t buf_len;
} sha256_ctx;

static void sha256_init(sha256_ctx *c) {
    c->state[0] = 0x6a09e667u;
    c->state[1] = 0xbb67ae85u;
    c->state[2] = 0x3c6ef372u;
    c->state[3] = 0xa54ff53au;
    c->state[4] = 0x510e527fu;
    c->state[5] = 0x9b05688cu;
    c->state[6] = 0x1f83d9abu;
    c->state[7] = 0x5be0cd19u;
    c->total_bits = 0;
    c->buf_len = 0;
}

static void sha256_compress(uint32_t state[8], const uint8_t block[64]) {
    uint32_t w[64];
    for (int i = 0; i < 16; ++i) w[i] = load_be32(block + 4 * i);
    for (int i = 16; i < 64; ++i) {
        uint32_t s0 = rotr32(w[i - 15], 7) ^ rotr32(w[i - 15], 18) ^ (w[i - 15] >> 3);
        uint32_t s1 = rotr32(w[i - 2], 17) ^ rotr32(w[i - 2], 19) ^ (w[i - 2] >> 10);
        w[i] = w[i - 16] + s0 + w[i - 7] + s1;
    }

    uint32_t a = state[0], b = state[1], c = state[2], d = state[3];
    uint32_t e = state[4], f = state[5], g = state[6], h = state[7];
    for (int i = 0; i < 64; ++i) {
        uint32_t s1 = rotr32(e, 6) ^ rotr32(e, 11) ^ rotr32(e, 25);
        uint32_t ch = (e & f) ^ ((~e) & g);
        uint32_t t1 = h + s1 + ch + k_sha256[i] + w[i];
        uint32_t s0 = rotr32(a, 2) ^ rotr32(a, 13) ^ rotr32(a, 22);
        uint32_t maj = (a & b) ^ (a & c) ^ (b & c);
        uint32_t t2 = s0 + maj;

        h = g; g = f; f = e; e = d + t1;
        d = c; c = b; b = a; a = t1 + t2;
    }

    state[0] += a; state[1] += b; state[2] += c; state[3] += d;
    state[4] += e; state[5] += f; state[6] += g; state[7] += h;
}

static void sha256_update(sha256_ctx *c, const void *data, size_t len) {
    const uint8_t *p = (const uint8_t *)data;
    c->total_bits += (uint64_t)len * 8u;
    if (c->buf_len > 0) {
        size_t take = 64 - c->buf_len;
        if (take > len) take = len;
        memcpy(c->buf + c->buf_len, p, take);
        c->buf_len += take;
        p += take;
        len -= take;
        if (c->buf_len == 64) {
            sha256_compress(c->state, c->buf);
            c->buf_len = 0;
        }
    }
    while (len >= 64) {
        sha256_compress(c->state, p);
        p += 64;
        len -= 64;
    }
    if (len > 0) {
        memcpy(c->buf, p, len);
        c->buf_len = len;
    }
}

static void sha256_final(sha256_ctx *c, uint8_t out[32]) {
    uint64_t bits = c->total_bits;
    uint8_t pad = 0x80u;
    sha256_update(c, &pad, 1);
    uint8_t zero[64] = {0};
    if (c->buf_len > 56) {
        sha256_update(c, zero, 64 - c->buf_len);
    }
    if (c->buf_len < 56) {
        sha256_update(c, zero, 56 - c->buf_len);
    }
    uint8_t len_be[8];
    for (int i = 0; i < 8; ++i) len_be[i] = (uint8_t)(bits >> (56 - 8 * i));
    sha256_update(c, len_be, 8);
    for (int i = 0; i < 8; ++i) store_be32(out + 4 * i, c->state[i]);
    secure_zero(c, sizeof *c);
}

void mcode_sha256(const void *data, size_t len, uint8_t out[MCODE_HASH_BYTES]) {
    sha256_ctx ctx;
    sha256_init(&ctx);
    if (data && len > 0) sha256_update(&ctx, data, len);
    sha256_final(&ctx, out);
}

void mcode_hmac_sha256(const void *key, size_t key_len,
                       const void *data, size_t data_len,
                       uint8_t out[MCODE_HASH_BYTES]) {
    uint8_t kblock[64] = {0};
    if (key && key_len > 64) {
        mcode_sha256(key, key_len, kblock);
    } else if (key && key_len > 0) {
        memcpy(kblock, key, key_len);
    }

    uint8_t ipad[64], opad[64];
    for (int i = 0; i < 64; ++i) {
        ipad[i] = (uint8_t)(kblock[i] ^ 0x36u);
        opad[i] = (uint8_t)(kblock[i] ^ 0x5cu);
    }

    uint8_t inner[32];
    sha256_ctx ctx;
    sha256_init(&ctx);
    sha256_update(&ctx, ipad, 64);
    if (data && data_len > 0) sha256_update(&ctx, data, data_len);
    sha256_final(&ctx, inner);

    sha256_init(&ctx);
    sha256_update(&ctx, opad, 64);
    sha256_update(&ctx, inner, 32);
    sha256_final(&ctx, out);

    secure_zero(kblock, sizeof kblock);
    secure_zero(ipad, sizeof ipad);
    secure_zero(opad, sizeof opad);
    secure_zero(inner, sizeof inner);
}

/* =========================================================================
 * ChaCha20 (RFC 7539)
 * ========================================================================= */

#define CHACHA_QR(a, b, c, d) do { \
    a += b; d ^= a; d = rotl32(d, 16); \
    c += d; b ^= c; b = rotl32(b, 12); \
    a += b; d ^= a; d = rotl32(d, 8);  \
    c += d; b ^= c; b = rotl32(b, 7);  \
} while (0)

static void chacha20_block(const uint8_t key[32], uint32_t counter,
                           const uint8_t nonce[12], uint8_t out[64]) {
    uint32_t s[16];
    s[0]  = 0x61707865u;
    s[1]  = 0x3320646eu;
    s[2]  = 0x79622d32u;
    s[3]  = 0x6b206574u;
    for (int i = 0; i < 8; ++i) s[4 + i] = load_le32(key + 4 * i);
    s[12] = counter;
    s[13] = load_le32(nonce + 0);
    s[14] = load_le32(nonce + 4);
    s[15] = load_le32(nonce + 8);

    uint32_t w[16];
    memcpy(w, s, sizeof w);
    for (int i = 0; i < 10; ++i) {
        CHACHA_QR(w[0], w[4], w[8],  w[12]);
        CHACHA_QR(w[1], w[5], w[9],  w[13]);
        CHACHA_QR(w[2], w[6], w[10], w[14]);
        CHACHA_QR(w[3], w[7], w[11], w[15]);
        CHACHA_QR(w[0], w[5], w[10], w[15]);
        CHACHA_QR(w[1], w[6], w[11], w[12]);
        CHACHA_QR(w[2], w[7], w[8],  w[13]);
        CHACHA_QR(w[3], w[4], w[9],  w[14]);
    }
    for (int i = 0; i < 16; ++i) store_le32(out + 4 * i, w[i] + s[i]);
    secure_zero(w, sizeof w);
    secure_zero(s, sizeof s);
}

static void chacha20_xor(const uint8_t key[32], uint32_t counter,
                         const uint8_t nonce[12],
                         const uint8_t *in, uint8_t *out, size_t len) {
    uint8_t stream[64];
    size_t off = 0;
    while (off < len) {
        chacha20_block(key, counter++, nonce, stream);
        size_t take = len - off;
        if (take > 64) take = 64;
        for (size_t i = 0; i < take; ++i) out[off + i] = (uint8_t)(in[off + i] ^ stream[i]);
        off += take;
    }
    secure_zero(stream, sizeof stream);
}

/* =========================================================================
 * Poly1305 (RFC 7539, portable 26-bit limb arithmetic)
 * ========================================================================= */

typedef struct {
    uint32_t r[5];
    uint32_t h[5];
    uint32_t pad[4];
    uint8_t buf[16];
    size_t buf_len;
} poly1305_ctx;

static void poly1305_init(poly1305_ctx *st, const uint8_t key[32]) {
    uint32_t t0 = load_le32(key + 0);
    uint32_t t1 = load_le32(key + 4);
    uint32_t t2 = load_le32(key + 8);
    uint32_t t3 = load_le32(key + 12);

    /* Clamp r per RFC 7539 */
    st->r[0] = ( t0                        ) & 0x03ffffffu;
    st->r[1] = ((t0 >> 26) | (t1 <<  6)    ) & 0x03ffff03u;
    st->r[2] = ((t1 >> 20) | (t2 << 12)    ) & 0x03ffc0ffu;
    st->r[3] = ((t2 >> 14) | (t3 << 18)    ) & 0x03f03fffu;
    st->r[4] = ( t3 >>  8                  ) & 0x000fffffu;

    for (int i = 0; i < 5; ++i) st->h[i] = 0;
    st->pad[0] = load_le32(key + 16);
    st->pad[1] = load_le32(key + 20);
    st->pad[2] = load_le32(key + 24);
    st->pad[3] = load_le32(key + 28);
    st->buf_len = 0;
}

static void poly1305_block(poly1305_ctx *st, const uint8_t block[16], bool is_final) {
    uint32_t hibit = is_final ? 0u : (1u << 24);
    uint32_t r0 = st->r[0], r1 = st->r[1], r2 = st->r[2], r3 = st->r[3], r4 = st->r[4];
    uint32_t s1 = r1 * 5u, s2 = r2 * 5u, s3 = r3 * 5u, s4 = r4 * 5u;

    uint32_t h0 = st->h[0], h1 = st->h[1], h2 = st->h[2], h3 = st->h[3], h4 = st->h[4];
    uint32_t t0 = load_le32(block + 0);
    uint32_t t1 = load_le32(block + 4);
    uint32_t t2 = load_le32(block + 8);
    uint32_t t3 = load_le32(block + 12);

    h0 += ( t0                        ) & 0x03ffffffu;
    h1 += ((t0 >> 26) | (t1 <<  6)    ) & 0x03ffffffu;
    h2 += ((t1 >> 20) | (t2 << 12)    ) & 0x03ffffffu;
    h3 += ((t2 >> 14) | (t3 << 18)    ) & 0x03ffffffu;
    h4 += ( t3 >>  8                  ) | hibit;

    uint64_t d0 = (uint64_t)h0 * r0 + (uint64_t)h1 * s4 + (uint64_t)h2 * s3 + (uint64_t)h3 * s2 + (uint64_t)h4 * s1;
    uint64_t d1 = (uint64_t)h0 * r1 + (uint64_t)h1 * r0 + (uint64_t)h2 * s4 + (uint64_t)h3 * s3 + (uint64_t)h4 * s2;
    uint64_t d2 = (uint64_t)h0 * r2 + (uint64_t)h1 * r1 + (uint64_t)h2 * r0 + (uint64_t)h3 * s4 + (uint64_t)h4 * s3;
    uint64_t d3 = (uint64_t)h0 * r3 + (uint64_t)h1 * r2 + (uint64_t)h2 * r1 + (uint64_t)h3 * r0 + (uint64_t)h4 * s4;
    uint64_t d4 = (uint64_t)h0 * r4 + (uint64_t)h1 * r3 + (uint64_t)h2 * r2 + (uint64_t)h3 * r1 + (uint64_t)h4 * r0;

    uint32_t c;
    c = (uint32_t)(d0 >> 26); h0 = (uint32_t)d0 & 0x03ffffffu; d1 += c;
    c = (uint32_t)(d1 >> 26); h1 = (uint32_t)d1 & 0x03ffffffu; d2 += c;
    c = (uint32_t)(d2 >> 26); h2 = (uint32_t)d2 & 0x03ffffffu; d3 += c;
    c = (uint32_t)(d3 >> 26); h3 = (uint32_t)d3 & 0x03ffffffu; d4 += c;
    c = (uint32_t)(d4 >> 26); h4 = (uint32_t)d4 & 0x03ffffffu; h0 += c * 5u;
    c = h0 >> 26;             h0 &= 0x03ffffffu;               h1 += c;

    st->h[0] = h0; st->h[1] = h1; st->h[2] = h2; st->h[3] = h3; st->h[4] = h4;
}

static void poly1305_update(poly1305_ctx *st, const uint8_t *data, size_t len) {
    if (st->buf_len > 0) {
        size_t take = 16 - st->buf_len;
        if (take > len) take = len;
        memcpy(st->buf + st->buf_len, data, take);
        st->buf_len += take;
        data += take;
        len -= take;
        if (st->buf_len == 16) {
            poly1305_block(st, st->buf, false);
            st->buf_len = 0;
        }
    }
    while (len >= 16) {
        poly1305_block(st, data, false);
        data += 16;
        len -= 16;
    }
    if (len > 0) {
        memcpy(st->buf, data, len);
        st->buf_len = len;
    }
}

static void poly1305_final(poly1305_ctx *st, uint8_t tag[16]) {
    if (st->buf_len > 0) {
        st->buf[st->buf_len] = 1;
        for (size_t i = st->buf_len + 1; i < 16; ++i) st->buf[i] = 0;
        poly1305_block(st, st->buf, true);
    }

    uint32_t h0 = st->h[0], h1 = st->h[1], h2 = st->h[2], h3 = st->h[3], h4 = st->h[4];
    uint32_t c;
    c = h1 >> 26; h1 &= 0x03ffffffu; h2 += c;
    c = h2 >> 26; h2 &= 0x03ffffffu; h3 += c;
    c = h3 >> 26; h3 &= 0x03ffffffu; h4 += c;
    c = h4 >> 26; h4 &= 0x03ffffffu; h0 += c * 5u;
    c = h0 >> 26; h0 &= 0x03ffffffu; h1 += c;

    /* Compute h + (-p) */
    uint32_t g0 = h0 + 5u; c = g0 >> 26; g0 &= 0x03ffffffu;
    uint32_t g1 = h1 + c;  c = g1 >> 26; g1 &= 0x03ffffffu;
    uint32_t g2 = h2 + c;  c = g2 >> 26; g2 &= 0x03ffffffu;
    uint32_t g3 = h3 + c;  c = g3 >> 26; g3 &= 0x03ffffffu;
    uint32_t g4 = h4 + c - (1u << 26);

    uint32_t mask = (g4 >> 31) - 1u; /* 0xffffffff if h >= p, else 0 */
    g0 &= mask; g1 &= mask; g2 &= mask; g3 &= mask; g4 &= mask;
    mask = ~mask;
    h0 = (h0 & mask) | g0;
    h1 = (h1 & mask) | g1;
    h2 = (h2 & mask) | g2;
    h3 = (h3 & mask) | g3;
    h4 = (h4 & mask) | g4;

    uint64_t f0 = (uint64_t)((h0      ) | (h1 << 26)) + st->pad[0];
    uint64_t f1 = (uint64_t)((h1 >>  6) | (h2 << 20)) + st->pad[1] + (f0 >> 32);
    uint64_t f2 = (uint64_t)((h2 >> 12) | (h3 << 14)) + st->pad[2] + (f1 >> 32);
    uint64_t f3 = (uint64_t)((h3 >> 18) | (h4 <<  8)) + st->pad[3] + (f2 >> 32);

    store_le32(tag +  0, (uint32_t)f0);
    store_le32(tag +  4, (uint32_t)f1);
    store_le32(tag +  8, (uint32_t)f2);
    store_le32(tag + 12, (uint32_t)f3);
    secure_zero(st, sizeof *st);
}

static void poly1305_aead_tag(const uint8_t key[32], const uint8_t nonce[12],
                              const void *aad, size_t aad_len,
                              const uint8_t *cipher, size_t cipher_len,
                              uint8_t tag[16]) {
    uint8_t otk[64];
    chacha20_block(key, 0, nonce, otk);

    poly1305_ctx st;
    poly1305_init(&st, otk);
    static const uint8_t zeros[16] = {0};

    if (aad && aad_len > 0) {
        poly1305_update(&st, (const uint8_t *)aad, aad_len);
        size_t rem = aad_len % 16;
        if (rem) poly1305_update(&st, zeros, 16 - rem);
    }
    if (cipher && cipher_len > 0) {
        poly1305_update(&st, cipher, cipher_len);
        size_t rem = cipher_len % 16;
        if (rem) poly1305_update(&st, zeros, 16 - rem);
    }
    uint8_t lens[16];
    store_le64(lens + 0, (uint64_t)aad_len);
    store_le64(lens + 8, (uint64_t)cipher_len);
    poly1305_update(&st, lens, 16);
    poly1305_final(&st, tag);
    secure_zero(otk, sizeof otk);
}

void mcode_aead_encrypt(const uint8_t key[MCODE_KEY_BYTES],
                        const uint8_t nonce[MCODE_NONCE_BYTES],
                        const void *aad, size_t aad_len,
                        const void *plain, size_t plain_len,
                        uint8_t *cipher_out,
                        uint8_t tag_out[MCODE_TAG_BYTES]) {
    if (plain_len > 0) {
        chacha20_xor(key, 1, nonce, (const uint8_t *)plain, cipher_out, plain_len);
    }
    poly1305_aead_tag(key, nonce, aad, aad_len, cipher_out, plain_len, tag_out);
}

bool mcode_aead_decrypt(const uint8_t key[MCODE_KEY_BYTES],
                        const uint8_t nonce[MCODE_NONCE_BYTES],
                        const void *aad, size_t aad_len,
                        const void *cipher, size_t cipher_len,
                        const uint8_t tag[MCODE_TAG_BYTES],
                        uint8_t *plain_out) {
    uint8_t expected[16];
    poly1305_aead_tag(key, nonce, aad, aad_len, (const uint8_t *)cipher, cipher_len, expected);
    bool ok = mcode_ct_equal(expected, tag, 16);
    secure_zero(expected, sizeof expected);
    if (!ok) {
        if (plain_out && cipher_len > 0) memset(plain_out, 0, cipher_len);
        return false;
    }
    if (cipher_len > 0) {
        chacha20_xor(key, 1, nonce, (const uint8_t *)cipher, plain_out, cipher_len);
    }
    return true;
}

bool mcode_relay_gen_key(char *out, size_t cap) {
    if (!out || cap < MCODE_RELAY_KEY_STR_LEN + 1) return false;
    uint8_t raw[32];
    if (!mcode_random_bytes(raw, sizeof raw)) return false;
    static const char hex[] = "0123456789abcdef";
    out[0] = 'm'; out[1] = 'c'; out[2] = 'r'; out[3] = '_';
    for (int i = 0; i < 32; ++i) {
        out[4 + i * 2]     = hex[(raw[i] >> 4) & 0x0f];
        out[4 + i * 2 + 1] = hex[raw[i] & 0x0f];
    }
    out[68] = '\0';
    secure_zero(raw, sizeof raw);
    return true;
}

bool mcode_relay_derive_master_key(const char *key_str, uint8_t out[MCODE_KEY_BYTES]) {
    if (!key_str || !out) return false;
    while (*key_str == ' ' || *key_str == '\t' || *key_str == '\r' || *key_str == '\n') ++key_str;
    size_t len = strlen(key_str);
    while (len > 0 && (key_str[len - 1] == ' ' || key_str[len - 1] == '\t' ||
                       key_str[len - 1] == '\r' || key_str[len - 1] == '\n')) {
        --len;
    }
    if (len == 0) return false;
    static const char prefix[] = "mcode-relay-master-v1:";
    sha256_ctx ctx;
    sha256_init(&ctx);
    sha256_update(&ctx, prefix, sizeof(prefix) - 1);
    sha256_update(&ctx, key_str, len);
    sha256_final(&ctx, out);
    return true;
}
