/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * MinimalAppleSEPRegistry.c — Pure-C keybag state machine, pure-integer
 * SHA-256/HMAC-SHA256 verifier, nonce-bound AEAD blob sealing (v2), and
 * selector-deduplicated audit ring for MinimalAppleSEP (0.2.0-hardened).
 *
 * Zero XNU dependencies, zero floating-point/NEON instructions, constant-time
 * tag comparison, monotonic lockout enforcement, and Fail-Closed semantics.
 */
#include "MinimalAppleSEPRegistry.h"

#ifdef KERNEL
extern int snprintf(char *str, size_t size, const char *format, ...);
#else
#include <stdio.h>
#endif
#include <string.h>

/* ---------------- Constant-time primitives ---------------- */
static void secure_zero(void *ptr, size_t len) {
    volatile uint8_t *p = (volatile uint8_t *)ptr;
    while (len--) {
        *p++ = 0u;
    }
}

static int ct_memeq(const uint8_t *a, const uint8_t *b, size_t len) {
    uint8_t diff = 0u;
    for (size_t i = 0; i < len; ++i) {
        diff |= (uint8_t)(a[i] ^ b[i]);
    }
    return diff == 0u;
}

static void put_le32(uint8_t out[4], uint32_t v) {
    out[0] = (uint8_t)(v & 0xffu);
    out[1] = (uint8_t)((v >> 8) & 0xffu);
    out[2] = (uint8_t)((v >> 16) & 0xffu);
    out[3] = (uint8_t)((v >> 24) & 0xffu);
}

static uint32_t get_le32(const uint8_t in[4]) {
    return (uint32_t)in[0] |
           ((uint32_t)in[1] << 8) |
           ((uint32_t)in[2] << 16) |
           ((uint32_t)in[3] << 24);
}

static void put_le64(uint8_t out[8], uint64_t v) {
    for (unsigned i = 0; i < 8u; ++i) {
        out[i] = (uint8_t)((v >> (i * 8u)) & 0xffu);
    }
}

/* ---------------- Compact pure-integer SHA-256 ---------------- */
typedef struct {
    uint32_t state[8];
    uint64_t bitlen;
    uint8_t  data[64];
    size_t   datalen;
} SepSha256Ctx;

static const uint32_t kSha256K[64] = {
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
    0x90befffau, 0xa4506cebu, 0xbef9a3f7u, 0xc67178f2u
};

static inline uint32_t rotr32(uint32_t x, unsigned n) {
    return (x >> n) | (x << (32u - n));
}

static void sha256_transform(SepSha256Ctx *ctx, const uint8_t block[64]) {
    uint32_t m[64];
    for (int i = 0; i < 16; ++i) {
        m[i] = ((uint32_t)block[i * 4 + 0] << 24) |
               ((uint32_t)block[i * 4 + 1] << 16) |
               ((uint32_t)block[i * 4 + 2] << 8)  |
               ((uint32_t)block[i * 4 + 3]);
    }
    for (int i = 16; i < 64; ++i) {
        uint32_t s0 = rotr32(m[i - 15], 7) ^ rotr32(m[i - 15], 18) ^ (m[i - 15] >> 3);
        uint32_t s1 = rotr32(m[i - 2], 17) ^ rotr32(m[i - 2], 19) ^ (m[i - 2] >> 10);
        m[i] = m[i - 16] + s0 + m[i - 7] + s1;
    }

    uint32_t a = ctx->state[0], b = ctx->state[1], c = ctx->state[2], d = ctx->state[3];
    uint32_t e = ctx->state[4], f = ctx->state[5], g = ctx->state[6], h = ctx->state[7];

    for (int i = 0; i < 64; ++i) {
        uint32_t S1 = rotr32(e, 6) ^ rotr32(e, 11) ^ rotr32(e, 25);
        uint32_t ch = (e & f) ^ ((~e) & g);
        uint32_t t1 = h + S1 + ch + kSha256K[i] + m[i];
        uint32_t S0 = rotr32(a, 2) ^ rotr32(a, 13) ^ rotr32(a, 22);
        uint32_t maj = (a & b) ^ (a & c) ^ (b & c);
        uint32_t t2 = S0 + maj;

        h = g; g = f; f = e; e = d + t1;
        d = c; c = b; b = a; a = t1 + t2;
    }

    ctx->state[0] += a; ctx->state[1] += b; ctx->state[2] += c; ctx->state[3] += d;
    ctx->state[4] += e; ctx->state[5] += f; ctx->state[6] += g; ctx->state[7] += h;
}

static void sha256_init(SepSha256Ctx *ctx) {
    ctx->datalen = 0u;
    ctx->bitlen = 0u;
    ctx->state[0] = 0x6a09e667u; ctx->state[1] = 0xbb67ae85u;
    ctx->state[2] = 0x3c6ef372u; ctx->state[3] = 0xa54ff53au;
    ctx->state[4] = 0x510e527fu; ctx->state[5] = 0x9b05688cu;
    ctx->state[6] = 0x1f83d9abu; ctx->state[7] = 0x5be0cd19u;
}

static void sha256_update(SepSha256Ctx *ctx, const uint8_t *data, size_t len) {
    for (size_t i = 0; i < len; ++i) {
        ctx->data[ctx->datalen++] = data[i];
        if (ctx->datalen == 64u) {
            sha256_transform(ctx, ctx->data);
            ctx->bitlen += 512u;
            ctx->datalen = 0u;
        }
    }
}

static void sha256_final(SepSha256Ctx *ctx, uint8_t hash[32]) {
    size_t i = ctx->datalen;
    ctx->bitlen += (uint64_t)ctx->datalen * 8u;
    ctx->data[i++] = 0x80u;
    if (i > 56u) {
        while (i < 64u) ctx->data[i++] = 0u;
        sha256_transform(ctx, ctx->data);
        i = 0u;
    }
    while (i < 56u) ctx->data[i++] = 0u;
    for (int j = 7; j >= 0; --j) {
        ctx->data[56 + (7 - j)] = (uint8_t)((ctx->bitlen >> (j * 8)) & 0xffu);
    }
    sha256_transform(ctx, ctx->data);
    for (int j = 0; j < 8; ++j) {
        hash[j * 4 + 0] = (uint8_t)((ctx->state[j] >> 24) & 0xffu);
        hash[j * 4 + 1] = (uint8_t)((ctx->state[j] >> 16) & 0xffu);
        hash[j * 4 + 2] = (uint8_t)((ctx->state[j] >> 8) & 0xffu);
        hash[j * 4 + 3] = (uint8_t)(ctx->state[j] & 0xffu);
    }
}

static void hmac_sha256(const uint8_t *key, size_t keyLen,
                        const uint8_t *msg1, size_t len1,
                        const uint8_t *msg2, size_t len2,
                        uint8_t out[32]) {
    uint8_t kpad[64];
    uint8_t ipad[64];
    uint8_t opad[64];
    uint8_t inner[32];

    memset(kpad, 0, sizeof(kpad));
    if (keyLen > 64u) {
        SepSha256Ctx kc;
        sha256_init(&kc);
        sha256_update(&kc, key, keyLen);
        sha256_final(&kc, kpad);
    } else {
        memcpy(kpad, key, keyLen);
    }

    for (size_t i = 0; i < 64u; ++i) {
        ipad[i] = (uint8_t)(kpad[i] ^ 0x36u);
        opad[i] = (uint8_t)(kpad[i] ^ 0x5cu);
    }

    SepSha256Ctx ic;
    sha256_init(&ic);
    sha256_update(&ic, ipad, 64u);
    if (msg1 && len1) sha256_update(&ic, msg1, len1);
    if (msg2 && len2) sha256_update(&ic, msg2, len2);
    sha256_final(&ic, inner);

    SepSha256Ctx oc;
    sha256_init(&oc);
    sha256_update(&oc, opad, 64u);
    sha256_update(&oc, inner, 32u);
    sha256_final(&oc, out);

    secure_zero(kpad, sizeof(kpad));
    secure_zero(ipad, sizeof(ipad));
    secure_zero(opad, sizeof(opad));
    secure_zero(inner, sizeof(inner));
}

/* ---------------- Compact pure-integer SHA-512 & PBKDF2-HMAC-SHA512 ---------------- */
typedef struct {
    uint64_t state[8];
    uint64_t bitlenLo;
    uint64_t bitlenHi;
    uint8_t  data[128];
    size_t   datalen;
} SepSha512Ctx;

static const uint64_t kSha512K[80] = {
    0x428a2f98d728ae22ULL, 0x7137449123ef65cdULL, 0xb5c0fbcfec4d3b2fULL, 0xe9b5dba58189dbbcULL,
    0x3956c25bf348b538ULL, 0x59f111f1b605d019ULL, 0x923f82a4af194f9bULL, 0xab1c5ed5da6d8118ULL,
    0xd807aa98a3030242ULL, 0x12835b0145706fbeULL, 0x243185be4ee4b28cULL, 0x550c7dc3d5ffb4e2ULL,
    0x72be5d74f27b896fULL, 0x80deb1fe3b1696b1ULL, 0x9bdc06a725c71235ULL, 0xc19bf174cf692694ULL,
    0xe49b69c19ef14ad2ULL, 0xefbe4786384f25e3ULL, 0x0fc19dc68b8cd5b5ULL, 0x240ca1cc77ac9c65ULL,
    0x2de92c6f592b0275ULL, 0x4a7484aa6ea6e483ULL, 0x5cb0a9dcbd41fbd4ULL, 0x76f988da831153b5ULL,
    0x983e5152ee66dfabULL, 0xa831c66d2db43210ULL, 0xb00327c898fb213fULL, 0xbf597fc7beef0ee4ULL,
    0xc6e00bf33da88fc2ULL, 0xd5a79147930aa725ULL, 0x06ca6351e003826fULL, 0x142929670a0e6e70ULL,
    0x27b70a8546d22ffcULL, 0x2e1b21385c26c926ULL, 0x4d2c6dfc5ac42aedULL, 0x53380d139d95b3dfULL,
    0x650a73548baf63deULL, 0x766a0abb3c77b2a8ULL, 0x81c2c92e47edaee6ULL, 0x92722c851482353bULL,
    0xa2bfe8a14cf10364ULL, 0xa81a664bbc423001ULL, 0xc24b8b70d0f89791ULL, 0xc76c51a30654be30ULL,
    0xd192e819d6ef5218ULL, 0xd69906245565a910ULL, 0xf40e35855771202aULL, 0x106aa07032bbd1b8ULL,
    0x19a4c116b8d2d0c8ULL, 0x1e376c085141ab53ULL, 0x2748774cdf8eeb99ULL, 0x34b0bcb5e19b48a8ULL,
    0x391c0cb3c5c95a63ULL, 0x4ed8aa4ae3418acbULL, 0x5b9cca4f7763e373ULL, 0x682e6ff3d6b2b8a3ULL,
    0x748f82ee5defb2fcULL, 0x78a5636f43172f60ULL, 0x84c87814a1f0ab72ULL, 0x8cc702081a6439ecULL,
    0x90befffa23631e28ULL, 0xa4506cebde82bde9ULL, 0xbef9a3f7b2c67915ULL, 0xc67178f2e372532bULL,
    0xca273eceea26619cULL, 0xd186b8c721c0c207ULL, 0xeada7dd6cde0eb1eULL, 0xf57d4f7fee6ed178ULL,
    0x06f067aa72176fbaULL, 0x0a637dc5a2c898a6ULL, 0x113f9804bef90daeULL, 0x1b710b35131c471bULL,
    0x28db77f523047d84ULL, 0x32caab7b40c72493ULL, 0x3c9ebe0a15c9bebcULL, 0x431d67c49c100d4cULL,
    0x4cc5d4becb3e42b6ULL, 0x597f299cfc657e2aULL, 0x5fcb6fab3ad6faecULL, 0x6c44198c4a475817ULL
};

static inline uint64_t rotr64(uint64_t x, unsigned n) {
    return (x >> n) | (x << (64u - n));
}

static void sha512_transform(SepSha512Ctx *ctx, const uint8_t block[128]) {
    uint64_t m[80];
    for (int i = 0; i < 16; ++i) {
        m[i] = ((uint64_t)block[i * 8 + 0] << 56) | ((uint64_t)block[i * 8 + 1] << 48) |
               ((uint64_t)block[i * 8 + 2] << 40) | ((uint64_t)block[i * 8 + 3] << 32) |
               ((uint64_t)block[i * 8 + 4] << 24) | ((uint64_t)block[i * 8 + 5] << 16) |
               ((uint64_t)block[i * 8 + 6] << 8)  | ((uint64_t)block[i * 8 + 7]);
    }
    for (int i = 16; i < 80; ++i) {
        uint64_t s0 = rotr64(m[i - 15], 1) ^ rotr64(m[i - 15], 8) ^ (m[i - 15] >> 7);
        uint64_t s1 = rotr64(m[i - 2], 19) ^ rotr64(m[i - 2], 61) ^ (m[i - 2] >> 6);
        m[i] = m[i - 16] + s0 + m[i - 7] + s1;
    }

    uint64_t a = ctx->state[0], b = ctx->state[1], c = ctx->state[2], d = ctx->state[3];
    uint64_t e = ctx->state[4], f = ctx->state[5], g = ctx->state[6], h = ctx->state[7];

    for (int i = 0; i < 80; ++i) {
        uint64_t S1 = rotr64(e, 14) ^ rotr64(e, 18) ^ rotr64(e, 41);
        uint64_t ch = (e & f) ^ ((~e) & g);
        uint64_t t1 = h + S1 + ch + kSha512K[i] + m[i];
        uint64_t S0 = rotr64(a, 28) ^ rotr64(a, 34) ^ rotr64(a, 39);
        uint64_t maj = (a & b) ^ (a & c) ^ (b & c);
        uint64_t t2 = S0 + maj;

        h = g; g = f; f = e; e = d + t1;
        d = c; c = b; b = a; a = t1 + t2;
    }

    ctx->state[0] += a; ctx->state[1] += b; ctx->state[2] += c; ctx->state[3] += d;
    ctx->state[4] += e; ctx->state[5] += f; ctx->state[6] += g; ctx->state[7] += h;
}

static void sha512_init(SepSha512Ctx *ctx) {
    ctx->datalen = 0u;
    ctx->bitlenLo = 0u;
    ctx->bitlenHi = 0u;
    ctx->state[0] = 0x6a09e667f3bcc908ULL; ctx->state[1] = 0xbb67ae8584caa73bULL;
    ctx->state[2] = 0x3c6ef372fe94f82bULL; ctx->state[3] = 0xa54ff53a5f1d36f1ULL;
    ctx->state[4] = 0x510e527fade682d1ULL; ctx->state[5] = 0x9b05688c2b3e6c1fULL;
    ctx->state[6] = 0x1f83d9abfb41bd6bULL; ctx->state[7] = 0x5be0cd19137e2179ULL;
}

static void sha512_add_bits(SepSha512Ctx *ctx, uint64_t bits) {
    uint64_t prev = ctx->bitlenLo;
    ctx->bitlenLo += bits;
    if (ctx->bitlenLo < prev) {
        ctx->bitlenHi++;
    }
}

static void sha512_update(SepSha512Ctx *ctx, const uint8_t *data, size_t len) {
    for (size_t i = 0; i < len; ++i) {
        ctx->data[ctx->datalen++] = data[i];
        if (ctx->datalen == 128u) {
            sha512_transform(ctx, ctx->data);
            sha512_add_bits(ctx, 1024u);
            ctx->datalen = 0u;
        }
    }
}

static void sha512_final(SepSha512Ctx *ctx, uint8_t hash[64]) {
    size_t i = ctx->datalen;
    sha512_add_bits(ctx, (uint64_t)ctx->datalen * 8u);
    ctx->data[i++] = 0x80u;
    if (i > 112u) {
        while (i < 128u) ctx->data[i++] = 0u;
        sha512_transform(ctx, ctx->data);
        i = 0u;
    }
    while (i < 112u) ctx->data[i++] = 0u;
    for (int j = 7; j >= 0; --j) {
        ctx->data[112 + (7 - j)] = (uint8_t)((ctx->bitlenHi >> (j * 8)) & 0xffu);
        ctx->data[120 + (7 - j)] = (uint8_t)((ctx->bitlenLo >> (j * 8)) & 0xffu);
    }
    sha512_transform(ctx, ctx->data);
    for (int j = 0; j < 8; ++j) {
        hash[j * 8 + 0] = (uint8_t)((ctx->state[j] >> 56) & 0xffu);
        hash[j * 8 + 1] = (uint8_t)((ctx->state[j] >> 48) & 0xffu);
        hash[j * 8 + 2] = (uint8_t)((ctx->state[j] >> 40) & 0xffu);
        hash[j * 8 + 3] = (uint8_t)((ctx->state[j] >> 32) & 0xffu);
        hash[j * 8 + 4] = (uint8_t)((ctx->state[j] >> 24) & 0xffu);
        hash[j * 8 + 5] = (uint8_t)((ctx->state[j] >> 16) & 0xffu);
        hash[j * 8 + 6] = (uint8_t)((ctx->state[j] >> 8) & 0xffu);
        hash[j * 8 + 7] = (uint8_t)(ctx->state[j] & 0xffu);
    }
}

static void pbkdf2_hmac_sha512_block1(const uint8_t *pass, size_t passLen,
                                      const uint8_t *salt, size_t saltLen,
                                      uint32_t iterations,
                                      uint8_t out64[64]) {
    uint8_t kpad[128];
    uint8_t ipad[128];
    uint8_t opad[128];
    memset(kpad, 0, sizeof(kpad));
    if (passLen > 128u) {
        SepSha512Ctx kc;
        sha512_init(&kc);
        sha512_update(&kc, pass, passLen);
        sha512_final(&kc, kpad);
    } else if (passLen > 0u) {
        memcpy(kpad, pass, passLen);
    }
    for (size_t i = 0; i < 128u; ++i) {
        ipad[i] = (uint8_t)(kpad[i] ^ 0x36u);
        opad[i] = (uint8_t)(kpad[i] ^ 0x5cu);
    }

    /* Precompute inner/outer base states so each iteration skips key-block transform. */
    SepSha512Ctx baseInner, baseOuter;
    sha512_init(&baseInner);
    sha512_update(&baseInner, ipad, 128u);
    sha512_init(&baseOuter);
    sha512_update(&baseOuter, opad, 128u);

    uint8_t u[64];
    uint8_t t[64];
    uint8_t beOne[4] = { 0u, 0u, 0u, 1u };

    /* U_1 = PRF(pass, salt || INT_32_BE(1)) */
    SepSha512Ctx ic = baseInner;
    if (salt && saltLen > 0u) sha512_update(&ic, salt, saltLen);
    sha512_update(&ic, beOne, 4u);
    sha512_final(&ic, u);

    SepSha512Ctx oc = baseOuter;
    sha512_update(&oc, u, 64u);
    sha512_final(&oc, u);
    memcpy(t, u, 64u);

    for (uint32_t it = 1u; it < iterations; ++it) {
        ic = baseInner;
        sha512_update(&ic, u, 64u);
        sha512_final(&ic, u);

        oc = baseOuter;
        sha512_update(&oc, u, 64u);
        sha512_final(&oc, u);

        for (size_t j = 0; j < 64u; ++j) {
            t[j] ^= u[j];
        }
    }

    memcpy(out64, t, 64u);
    secure_zero(kpad, sizeof(kpad));
    secure_zero(ipad, sizeof(ipad));
    secure_zero(opad, sizeof(opad));
    secure_zero(&baseInner, sizeof(baseInner));
    secure_zero(&baseOuter, sizeof(baseOuter));
    secure_zero(&ic, sizeof(ic));
    secure_zero(&oc, sizeof(oc));
    secure_zero(u, sizeof(u));
    secure_zero(t, sizeof(t));
}

/* ---------------- Built-in backends ---------------- */
static int32_t sw_init_root_key(void *ctx, uint8_t rootKeyOut[MINIMAL_SEP_ROOT_KEY_LEN]) {
    static const uint8_t kDomain[] = "MinimalAppleSEP-SoftwareVault-v2";
    const uint8_t *seed = (const uint8_t *)ctx;
    size_t seedLen = seed ? 16u : 0u;
    hmac_sha256(kDomain, sizeof(kDomain) - 1u, seed, seedLen, NULL, 0u, rootKeyOut);
    return kMinimalSepStatusSuccess;
}

static const MinimalSepBackendOps kSoftwareBackend = {
    .kind         = kMinimalSepBackendSoftware,
    .name         = "software-ephemeral",
    .capabilities = kMinimalSepCapSoftwareVault | kMinimalSepCapAcmBridge | kMinimalSepCapNonceSealing,
    .initRootKey  = sw_init_root_key,
    .readSlot     = NULL,
    .writeSlot    = NULL
};

/* Weak default board hooks (overridden by strong board definitions when present).
 * Define MINIMAL_SEP_HAVE_PLATFORM_BRIDGE=1 when linking a static archive board
 * bridge (e.g. MinimalAppleSEPUkeBridge.o) so ld is forced to pull it in. */
#ifndef MINIMAL_SEP_HAVE_PLATFORM_BRIDGE
__attribute__((weak)) int32_t minimal_sep_board_platform_derive_key(uint8_t keyOut[MINIMAL_SEP_ROOT_KEY_LEN]) {
    if (keyOut) secure_zero(keyOut, MINIMAL_SEP_ROOT_KEY_LEN);
    return kMinimalSepStatusUnsupported;
}
#endif

#ifndef MINIMAL_SEP_HAVE_QTEE_BRIDGE
__attribute__((weak)) int32_t minimal_sep_board_qtee_derive_key(uint8_t keyOut[MINIMAL_SEP_ROOT_KEY_LEN]) {
    if (keyOut) secure_zero(keyOut, MINIMAL_SEP_ROOT_KEY_LEN);
    return kMinimalSepStatusUnsupported;
}
__attribute__((weak)) const char *minimal_sep_board_qtee_diag(void) {
    return "unwired";
}
#endif

static int32_t platform_init_root_key(void *ctx, uint8_t rootKeyOut[MINIMAL_SEP_ROOT_KEY_LEN]) {
    (void)ctx;
    return minimal_sep_board_platform_derive_key(rootKeyOut);
}

static const MinimalSepBackendOps kPlatformBackend = {
    .kind         = kMinimalSepBackendPlatformId,
    .name         = "platform-identity",
    .capabilities = kMinimalSepCapPlatformBound | kMinimalSepCapAcmBridge | kMinimalSepCapNonceSealing,
    .initRootKey  = platform_init_root_key,
    .readSlot     = NULL,
    .writeSlot    = NULL
};

static int32_t qtee_init_root_key(void *ctx, uint8_t rootKeyOut[MINIMAL_SEP_ROOT_KEY_LEN]) {
    (void)ctx;
    /* Fail-Closed until board wires real QTEE SMC TA + UFS RPMB key derivation. */
    return minimal_sep_board_qtee_derive_key(rootKeyOut);
}

static const MinimalSepBackendOps kQteeBackend = {
    .kind         = kMinimalSepBackendQteeRpmb,
    .name         = "qtee-rpmb",
    .capabilities = kMinimalSepCapQteeTransport | kMinimalSepCapUfsRpmb |
                    kMinimalSepCapAcmBridge | kMinimalSepCapNonceSealing,
    .initRootKey  = qtee_init_root_key,
    .readSlot     = NULL,
    .writeSlot    = NULL
};

const MinimalSepBackendOps *minimal_sep_software_backend(void) {
    return &kSoftwareBackend;
}

const MinimalSepBackendOps *minimal_sep_platform_backend(void) {
    return &kPlatformBackend;
}

const MinimalSepBackendOps *minimal_sep_qtee_backend(void) {
    return &kQteeBackend;
}

/* ---------------- Registry & Keybag State Machine ---------------- */
static MinimalSepKeybagSlot *find_keybag(MinimalSepRegistry *reg, int32_t handle) {
    if (!reg || handle < 0 || (uint32_t)handle >= MINIMAL_SEP_MAX_KEYBAGS) return NULL;
    return &reg->keybags[(uint32_t)handle];
}

static const MinimalSepKeybagSlot *find_keybag_const(const MinimalSepRegistry *reg, int32_t handle) {
    if (!reg || handle < 0 || (uint32_t)handle >= MINIMAL_SEP_MAX_KEYBAGS) return NULL;
    return &reg->keybags[(uint32_t)handle];
}

static uint32_t remaining_backoff_sec(const MinimalSepKeybagSlot *slot, uint64_t nowSec) {
    if (!slot || slot->lockoutUntilSec == 0u || nowSec >= slot->lockoutUntilSec) {
        return 0u;
    }
    uint64_t rem = slot->lockoutUntilSec - nowSec;
    return (rem > 0xffffffffu) ? 0xffffffffu : (uint32_t)rem;
}

static int check_and_refresh_lockout(MinimalSepKeybagSlot *slot, uint64_t nowSec) {
    if (!slot) return 0;
    if (slot->lockoutUntilSec > nowSec) {
        return 1;
    }
    if (slot->lockoutUntilSec != 0u && nowSec >= slot->lockoutUntilSec) {
        /* Lockout expired: reset streak so caller can attempt verification again. */
        slot->lockoutUntilSec = 0u;
        slot->failedCount = 0u;
    }
    return 0;
}

static void record_secret_failure(MinimalSepRegistry *reg,
                                  MinimalSepKeybagSlot *slot,
                                  uint64_t nowSec) {
    slot->unlocked = 0u;
    slot->failedCount++;
    reg->verifyFailures++;
    if (slot->failedCount >= MINIMAL_SEP_MAX_FAIL_STREAK) {
        slot->lockoutUntilSec = nowSec + (uint64_t)MINIMAL_SEP_LOCKOUT_SECONDS;
    }
}

static void derive_secret_verifier(const uint8_t rootKey[MINIMAL_SEP_ROOT_KEY_LEN],
                                   int32_t handle,
                                   const uint8_t salt[MINIMAL_SEP_SALT_LEN],
                                   const uint8_t *secret,
                                   size_t secretLen,
                                   uint8_t outTag[MINIMAL_SEP_TAG_LEN]) {
    uint8_t prefix[20];
    put_le32(prefix, (uint32_t)handle);
    memcpy(prefix + 4, salt, MINIMAL_SEP_SALT_LEN);

    uint8_t acc[32];
    hmac_sha256(rootKey, MINIMAL_SEP_ROOT_KEY_LEN, prefix, sizeof(prefix), secret, secretLen, acc);
    for (unsigned r = 0; r < 63u; ++r) {
        hmac_sha256(rootKey, MINIMAL_SEP_ROOT_KEY_LEN, acc, sizeof(acc), prefix, sizeof(prefix), acc);
    }
    memcpy(outTag, acc, MINIMAL_SEP_TAG_LEN);
    secure_zero(acc, sizeof(acc));
    secure_zero(prefix, sizeof(prefix));
}

int32_t minimal_sep_registry_init(MinimalSepRegistry *reg,
                                  uint32_t mode,
                                  const MinimalSepBackendOps *backend,
                                  void *backendCtx) {
    if (!reg || !backend || !backend->initRootKey) {
        return kMinimalSepStatusInvalidParam;
    }
    memset(reg, 0, sizeof(*reg));
    reg->mode = mode;
    reg->backend = backend;
    reg->backendCtx = backendCtx;
    reg->acmLinkPolicy = 1u; /* auto-link when ACM bridge is registered and ready */
    for (uint32_t i = 0; i < MINIMAL_SEP_MAX_KEYBAGS; ++i) {
        reg->keybags[i].handle = (int32_t)i;
    }

    int32_t rc = backend->initRootKey(backendCtx, reg->rootKey);
    if (rc != kMinimalSepStatusSuccess) {
        secure_zero(reg->rootKey, sizeof(reg->rootKey));
        reg->rootKeyReady = 0u;
        return rc;
    }
    reg->rootKeyReady = 1u;
    return kMinimalSepStatusSuccess;
}

void minimal_sep_registry_destroy(MinimalSepRegistry *reg) {
    if (!reg) return;
    secure_zero(reg, sizeof(*reg));
}

void minimal_sep_audit_record(MinimalSepRegistry *reg,
                              uint32_t selector,
                              size_t inSize,
                              size_t outSize,
                              int32_t status) {
    if (!reg) return;
    reg->totalCalls++;
    /* Deduplicate strictly by selector so size variants never evict new selectors. */
    for (uint32_t i = 0; i < reg->auditCount; ++i) {
        if (reg->audit[i].selector == selector) {
            reg->audit[i].lastInSize = (uint32_t)inSize;
            reg->audit[i].lastOutSize = (uint32_t)outSize;
            reg->audit[i].lastStatus = status;
            reg->audit[i].hits++;
            return;
        }
    }
    if (reg->auditCount < MINIMAL_SEP_AUDIT_SLOTS) {
        MinimalSepAuditEntry *e = &reg->audit[reg->auditCount++];
        e->selector = selector;
        e->lastInSize = (uint32_t)inSize;
        e->lastOutSize = (uint32_t)outSize;
        e->lastStatus = status;
        e->hits = 1u;
    }
}

size_t minimal_sep_format_audit(const MinimalSepRegistry *reg, char *buf, size_t bufSize) {
    if (!reg || !buf || bufSize == 0u) return 0u;
    size_t pos = 0u;
    buf[0] = '\0';
    for (uint32_t i = 0; i < reg->auditCount; ++i) {
        const MinimalSepAuditEntry *e = &reg->audit[i];
        int n = snprintf(buf + pos, bufSize - pos,
                         "%ssel=%u in=%u out=%u rc=%d hits=%u",
                         (i > 0u) ? " | " : "",
                         e->selector, e->lastInSize, e->lastOutSize, e->lastStatus, e->hits);
        if (n <= 0 || (size_t)n >= bufSize - pos) break;
        pos += (size_t)n;
    }
    return pos;
}

int32_t minimal_sep_get_capabilities(const MinimalSepRegistry *reg,
                                     MinimalSepCapabilities *outCaps) {
    if (!reg || !outCaps) return kMinimalSepStatusInvalidParam;
    outCaps->abiVersion = MINIMAL_SEP_ABI_VERSION;
    outCaps->mode = reg->mode;
    outCaps->backendKind = reg->backend ? (uint32_t)reg->backend->kind : kMinimalSepBackendNone;
    uint32_t caps = (reg->backend && reg->rootKeyReady) ? reg->backend->capabilities : 0u;
    if (minimal_sep_get_acm_link_mode(reg) == kMinimalSepAcmLinkLinked) {
        caps |= kMinimalSepCapAcmBridge;
    } else {
        caps &= ~kMinimalSepCapAcmBridge;
    }
    outCaps->capabilities = caps;
    return kMinimalSepStatusSuccess;
}

int32_t minimal_sep_get_keybag_state(const MinimalSepRegistry *reg,
                                     int32_t handle,
                                     uint64_t nowSec,
                                     MinimalSepKeybagState *outState) {
    const MinimalSepKeybagSlot *slot = find_keybag_const(reg, handle);
    if (!slot || !outState) return kMinimalSepStatusInvalidParam;
    uint32_t rem = remaining_backoff_sec(slot, nowSec);
    outState->handle = slot->handle;
    outState->configured = slot->configured;
    outState->unlocked = slot->unlocked;
    outState->failedCount = (slot->lockoutUntilSec != 0u && rem == 0u) ? 0u : slot->failedCount;
    outState->backoffSec = rem;
    return kMinimalSepStatusSuccess;
}

int32_t minimal_sep_set_secret(MinimalSepRegistry *reg,
                               const MinimalSepSecretReq *req,
                               uint64_t nowSec) {
    if (!reg || !req || !reg->rootKeyReady) return kMinimalSepStatusInvalidParam;
    if (reg->mode < 3u) return kMinimalSepStatusUnsupported; /* Fail-Closed in audit-only mode */
    if (req->secretLen == 0u || req->secretLen > MINIMAL_SEP_MAX_SECRET_LEN) {
        return kMinimalSepStatusInvalidParam;
    }

    MinimalSepKeybagSlot *slot = find_keybag(reg, req->handle);
    if (!slot) return kMinimalSepStatusInvalidParam;

    /* If already configured, enforce lockout and require current secret verification. */
    if (slot->configured) {
        if (req->newSecretLen == 0u || req->newSecretLen > MINIMAL_SEP_MAX_SECRET_LEN) {
            return kMinimalSepStatusInvalidParam;
        }
        reg->verifyAttempts++;
        if (check_and_refresh_lockout(slot, nowSec)) {
            slot->unlocked = 0u;
            return kMinimalSepStatusLocked;
        }
        int ok = 0;
        if (slot->verifierKind == kMinimalSepVerifierPbkdf2Sha512) {
            uint8_t check64[64];
            pbkdf2_hmac_sha512_block1(req->secret, req->secretLen,
                                      slot->pbkdf2Salt, slot->pbkdf2SaltLen,
                                      slot->pbkdf2Iterations, check64);
            ok = ct_memeq(check64, slot->pbkdf2Hash, slot->pbkdf2HashLen);
            secure_zero(check64, sizeof(check64));
        } else {
            uint8_t check[MINIMAL_SEP_TAG_LEN];
            derive_secret_verifier(reg->rootKey, slot->handle, slot->salt, req->secret, req->secretLen, check);
            ok = ct_memeq(check, slot->verifier, sizeof(check));
            secure_zero(check, sizeof(check));
        }
        if (!ok) {
            record_secret_failure(reg, slot, nowSec);
            return kMinimalSepStatusBadSecret;
        }
        /* Rotate salt & verifier */
        uint8_t saltSeed[32];
        hmac_sha256(reg->rootKey, MINIMAL_SEP_ROOT_KEY_LEN, slot->salt, MINIMAL_SEP_SALT_LEN,
                    req->newSecret, req->newSecretLen, saltSeed);
        memcpy(slot->salt, saltSeed, MINIMAL_SEP_SALT_LEN);
        secure_zero(saltSeed, sizeof(saltSeed));
        derive_secret_verifier(reg->rootKey, slot->handle, slot->salt,
                               req->newSecret, req->newSecretLen, slot->verifier);
        slot->verifierKind = kMinimalSepVerifierHmacSha256;
        slot->pbkdf2Iterations = 0u;
        slot->pbkdf2SaltLen = 0u;
        slot->pbkdf2HashLen = 0u;
        secure_zero(slot->pbkdf2Salt, sizeof(slot->pbkdf2Salt));
        secure_zero(slot->pbkdf2Hash, sizeof(slot->pbkdf2Hash));
        slot->failedCount = 0u;
        slot->lockoutUntilSec = 0u;
        slot->unlocked = 1u;
        return kMinimalSepStatusSuccess;
    }

    /* Initial enrollment */
    uint8_t saltSeed[32];
    uint8_t hBytes[4];
    put_le32(hBytes, (uint32_t)slot->handle);
    hmac_sha256(reg->rootKey, MINIMAL_SEP_ROOT_KEY_LEN, hBytes, sizeof(hBytes),
                req->secret, req->secretLen, saltSeed);
    memcpy(slot->salt, saltSeed, MINIMAL_SEP_SALT_LEN);
    secure_zero(saltSeed, sizeof(saltSeed));
    derive_secret_verifier(reg->rootKey, slot->handle, slot->salt, req->secret, req->secretLen, slot->verifier);
    slot->verifierKind = kMinimalSepVerifierHmacSha256;
    slot->configured = 1u;
    slot->unlocked = 1u;
    slot->failedCount = 0u;
    slot->lockoutUntilSec = 0u;
    return kMinimalSepStatusSuccess;
}

int32_t minimal_sep_set_pbkdf2_verifier(MinimalSepRegistry *reg,
                                        const MinimalSepPbkdf2VerifierReq *req) {
    if (!reg || !req || !reg->rootKeyReady) return kMinimalSepStatusInvalidParam;
    if (reg->mode < 3u) return kMinimalSepStatusUnsupported;
    if (req->iterations < MINIMAL_SEP_PBKDF2_MIN_ITER ||
        req->iterations > MINIMAL_SEP_PBKDF2_MAX_ITER ||
        req->saltLen == 0u || req->saltLen > MINIMAL_SEP_PBKDF2_SALT_LEN ||
        req->hashLen == 0u || req->hashLen > MINIMAL_SEP_PBKDF2_HASH_LEN) {
        return kMinimalSepStatusInvalidParam;
    }

    MinimalSepKeybagSlot *slot = find_keybag(reg, req->handle);
    if (!slot) return kMinimalSepStatusInvalidParam;

    /* Idempotent no-op if OpenDirectory verifier has not changed. */
    if (slot->configured &&
        slot->verifierKind == kMinimalSepVerifierPbkdf2Sha512 &&
        slot->pbkdf2Iterations == req->iterations &&
        slot->pbkdf2SaltLen == req->saltLen &&
        slot->pbkdf2HashLen == req->hashLen &&
        ct_memeq(slot->pbkdf2Salt, req->salt, req->saltLen) &&
        ct_memeq(slot->pbkdf2Hash, req->expectedHash, req->hashLen)) {
        return kMinimalSepStatusSuccess;
    }

    secure_zero(slot->salt, sizeof(slot->salt));
    secure_zero(slot->verifier, sizeof(slot->verifier));
    secure_zero(slot->pbkdf2Salt, sizeof(slot->pbkdf2Salt));
    secure_zero(slot->pbkdf2Hash, sizeof(slot->pbkdf2Hash));

    slot->verifierKind = kMinimalSepVerifierPbkdf2Sha512;
    slot->pbkdf2Iterations = req->iterations;
    slot->pbkdf2SaltLen = req->saltLen;
    slot->pbkdf2HashLen = req->hashLen;
    memcpy(slot->pbkdf2Salt, req->salt, req->saltLen);
    memcpy(slot->pbkdf2Hash, req->expectedHash, req->hashLen);
    slot->configured = 1u;
    slot->unlocked = 1u;
    slot->failedCount = 0u;
    slot->lockoutUntilSec = 0u;
    return kMinimalSepStatusSuccess;
}

int32_t minimal_sep_snapshot_verifier(MinimalSepRegistry *reg,
                                      int32_t handle,
                                      uint64_t nowSec,
                                      MinimalSepVerifierSnapshot *outSnap,
                                      MinimalSepVerifyResp *outLockedResp) {
    if (outSnap) memset(outSnap, 0, sizeof(*outSnap));
    if (outLockedResp) memset(outLockedResp, 0, sizeof(*outLockedResp));
    if (!reg || !outSnap) return kMinimalSepStatusInvalidParam;
    if (!reg->rootKeyReady || reg->mode < 3u) return kMinimalSepStatusUnsupported;

    MinimalSepKeybagSlot *slot = find_keybag(reg, handle);
    if (!slot) return kMinimalSepStatusInvalidParam;
    if (!slot->configured) return kMinimalSepStatusNotFound;

    reg->verifyAttempts++;
    if (check_and_refresh_lockout(slot, nowSec)) {
        slot->unlocked = 0u;
        if (outLockedResp) {
            outLockedResp->verified = 0u;
            outLockedResp->failedCount = slot->failedCount;
            outLockedResp->backoffSec = remaining_backoff_sec(slot, nowSec);
        }
        return kMinimalSepStatusLocked;
    }

    outSnap->handle = slot->handle;
    outSnap->verifierKind = slot->verifierKind;
    if (slot->verifierKind == kMinimalSepVerifierPbkdf2Sha512) {
        outSnap->pbkdf2Iterations = slot->pbkdf2Iterations;
        outSnap->pbkdf2SaltLen = slot->pbkdf2SaltLen;
        outSnap->pbkdf2HashLen = slot->pbkdf2HashLen;
        memcpy(outSnap->pbkdf2Salt, slot->pbkdf2Salt, slot->pbkdf2SaltLen);
        memcpy(outSnap->pbkdf2Hash, slot->pbkdf2Hash, slot->pbkdf2HashLen);
    } else {
        memcpy(outSnap->salt, slot->salt, sizeof(outSnap->salt));
        memcpy(outSnap->verifier, slot->verifier, sizeof(outSnap->verifier));
        memcpy(outSnap->rootKey, reg->rootKey, sizeof(outSnap->rootKey));
    }
    return kMinimalSepStatusSuccess;
}

int minimal_sep_eval_verifier(const MinimalSepVerifierSnapshot *snap,
                              const uint8_t *secret,
                              size_t secretLen) {
    if (!snap || !secret || secretLen == 0u || secretLen > MINIMAL_SEP_MAX_SECRET_LEN) {
        return 0;
    }
    if (snap->verifierKind == kMinimalSepVerifierPbkdf2Sha512) {
        if (snap->pbkdf2Iterations < MINIMAL_SEP_PBKDF2_MIN_ITER ||
            snap->pbkdf2Iterations > MINIMAL_SEP_PBKDF2_MAX_ITER ||
            snap->pbkdf2SaltLen == 0u || snap->pbkdf2SaltLen > MINIMAL_SEP_PBKDF2_SALT_LEN ||
            snap->pbkdf2HashLen == 0u || snap->pbkdf2HashLen > MINIMAL_SEP_PBKDF2_HASH_LEN) {
            return 0;
        }
        uint8_t check64[64];
        pbkdf2_hmac_sha512_block1(secret, secretLen,
                                  snap->pbkdf2Salt, snap->pbkdf2SaltLen,
                                  snap->pbkdf2Iterations, check64);
        int ok = ct_memeq(check64, snap->pbkdf2Hash, snap->pbkdf2HashLen);
        secure_zero(check64, sizeof(check64));
        return ok;
    }
    uint8_t check[MINIMAL_SEP_TAG_LEN];
    derive_secret_verifier(snap->rootKey, snap->handle, snap->salt, secret, secretLen, check);
    int ok = ct_memeq(check, snap->verifier, sizeof(check));
    secure_zero(check, sizeof(check));
    return ok;
}

void minimal_sep_wipe_verifier_snapshot(MinimalSepVerifierSnapshot *snap) {
    if (!snap) return;
    secure_zero(snap, sizeof(*snap));
}

int32_t minimal_sep_finish_verify(MinimalSepRegistry *reg,
                                  int32_t handle,
                                  uint64_t nowSec,
                                  int matched,
                                  MinimalSepVerifyResp *outResp) {
    if (outResp) memset(outResp, 0, sizeof(*outResp));
    if (!reg) return kMinimalSepStatusInvalidParam;
    MinimalSepKeybagSlot *slot = find_keybag(reg, handle);
    if (!slot) return kMinimalSepStatusInvalidParam;
    if (!slot->configured) return kMinimalSepStatusNotFound;

    if (!matched) {
        record_secret_failure(reg, slot, nowSec);
        if (outResp) {
            outResp->verified = 0u;
            outResp->failedCount = slot->failedCount;
            outResp->backoffSec = remaining_backoff_sec(slot, nowSec);
        }
        return kMinimalSepStatusBadSecret;
    }

    slot->failedCount = 0u;
    slot->lockoutUntilSec = 0u;
    slot->unlocked = 1u;
    if (outResp) {
        outResp->verified = 1u;
        outResp->failedCount = 0u;
        outResp->backoffSec = 0u;
    }
    return kMinimalSepStatusSuccess;
}

int32_t minimal_sep_verify_secret(MinimalSepRegistry *reg,
                                  const MinimalSepSecretReq *req,
                                  uint64_t nowSec,
                                  MinimalSepVerifyResp *outResp) {
    if (!reg || !req || !outResp) return kMinimalSepStatusInvalidParam;
    memset(outResp, 0, sizeof(*outResp));
    if (req->secretLen == 0u || req->secretLen > MINIMAL_SEP_MAX_SECRET_LEN) {
        return kMinimalSepStatusInvalidParam;
    }

    MinimalSepVerifierSnapshot snap;
    int32_t rc = minimal_sep_snapshot_verifier(reg, req->handle, nowSec, &snap, outResp);
    if (rc != kMinimalSepStatusSuccess) {
        minimal_sep_wipe_verifier_snapshot(&snap);
        return rc;
    }
    int ok = minimal_sep_eval_verifier(&snap, req->secret, req->secretLen);
    minimal_sep_wipe_verifier_snapshot(&snap);
    return minimal_sep_finish_verify(reg, req->handle, nowSec, ok, outResp);
}

int32_t minimal_sep_lock_keybag(MinimalSepRegistry *reg, int32_t handle) {
    MinimalSepKeybagSlot *slot = find_keybag(reg, handle);
    if (!slot) return kMinimalSepStatusInvalidParam;
    if (reg->mode < 3u) return kMinimalSepStatusUnsupported;
    slot->unlocked = 0u;
    return kMinimalSepStatusSuccess;
}

/*
 * Authenticated blob format v2 ("MSE2", 60-byte header):
 *   [0..3]   magic "MSE2"
 *   [4..7]   uint32_t handle (LE)
 *   [8..11]  uint32_t plainLen (LE)
 *   [12..27] 16B unique nonce (mixed with monotonic counter + optional entropy)
 *   [28..59] 32B HMAC-SHA256 tag over (header[0..27] || ciphertext)
 *   [60..]   keystream-XORed ciphertext (HMAC-CTR keyed by rootKey, handle, nonce)
 */
static void keystream_xor_v2(const uint8_t rootKey[MINIMAL_SEP_ROOT_KEY_LEN],
                             int32_t handle,
                             const uint8_t nonce[MINIMAL_SEP_NONCE_LEN],
                             const uint8_t *in, uint8_t *out, size_t len) {
    uint8_t block[32];
    uint8_t iv[28];
    iv[0] = 'M'; iv[1] = 'S'; iv[2] = 'E'; iv[3] = '2';
    put_le32(iv + 4, (uint32_t)handle);
    memcpy(iv + 8, nonce, MINIMAL_SEP_NONCE_LEN);

    uint32_t ctr = 0u;
    size_t off = 0u;
    while (off < len) {
        put_le32(iv + 24, ctr);
        hmac_sha256(rootKey, MINIMAL_SEP_ROOT_KEY_LEN, iv, sizeof(iv), NULL, 0u, block);
        size_t chunk = (len - off < 32u) ? (len - off) : 32u;
        for (size_t i = 0; i < chunk; ++i) {
            out[off + i] = (uint8_t)(in[off + i] ^ block[i]);
        }
        off += chunk;
        ctr++;
    }
    secure_zero(block, sizeof(block));
    secure_zero(iv, sizeof(iv));
}

int32_t minimal_sep_seal_blob(MinimalSepRegistry *reg,
                              int32_t handle,
                              const uint8_t *entropy16,
                              const uint8_t *plain,
                              size_t plainLen,
                              uint8_t *outBlob,
                              size_t outCap,
                              size_t *outLen) {
    if (!reg || !reg->rootKeyReady || !plain || !outBlob || !outLen) return kMinimalSepStatusInvalidParam;
    if (reg->mode < 3u) return kMinimalSepStatusUnsupported;
    if (!find_keybag_const(reg, handle)) return kMinimalSepStatusInvalidParam;
    if (plainLen == 0u || plainLen > MINIMAL_SEP_MAX_BLOB_LEN) return kMinimalSepStatusInvalidParam;
    if (outCap < MINIMAL_SEP_BLOB_HDR_V2_SIZE + plainLen) return kMinimalSepStatusInvalidParam;

    /* Derive unique 16B nonce from (counter, handle, optional caller entropy). */
    reg->nonceCounter++;
    uint8_t nonceInput[16];
    nonceInput[0] = 'N'; nonceInput[1] = 'C'; nonceInput[2] = 'E'; nonceInput[3] = '2';
    put_le32(nonceInput + 4, (uint32_t)handle);
    put_le64(nonceInput + 8, reg->nonceCounter);

    uint8_t nonceDigest[32];
    hmac_sha256(reg->rootKey, MINIMAL_SEP_ROOT_KEY_LEN,
                nonceInput, sizeof(nonceInput),
                entropy16, entropy16 ? MINIMAL_SEP_NONCE_LEN : 0u,
                nonceDigest);

    outBlob[0] = 'M'; outBlob[1] = 'S'; outBlob[2] = 'E'; outBlob[3] = '2';
    put_le32(outBlob + 4, (uint32_t)handle);
    put_le32(outBlob + 8, (uint32_t)plainLen);
    memcpy(outBlob + 12, nonceDigest, MINIMAL_SEP_NONCE_LEN);
    secure_zero(nonceDigest, sizeof(nonceDigest));
    secure_zero(nonceInput, sizeof(nonceInput));

    keystream_xor_v2(reg->rootKey, handle, outBlob + 12,
                     plain, outBlob + MINIMAL_SEP_BLOB_HDR_V2_SIZE, plainLen);
    hmac_sha256(reg->rootKey, MINIMAL_SEP_ROOT_KEY_LEN,
                outBlob, 28u,
                outBlob + MINIMAL_SEP_BLOB_HDR_V2_SIZE, plainLen,
                outBlob + 28u);
    *outLen = MINIMAL_SEP_BLOB_HDR_V2_SIZE + plainLen;
    return kMinimalSepStatusSuccess;
}

int32_t minimal_sep_unseal_blob(const MinimalSepRegistry *reg,
                                int32_t handle,
                                const uint8_t *blob,
                                size_t blobLen,
                                uint8_t *outPlain,
                                size_t outCap,
                                size_t *outLen) {
    if (!reg || !reg->rootKeyReady || !blob || !outPlain || !outLen) return kMinimalSepStatusInvalidParam;
    if (reg->mode < 3u) return kMinimalSepStatusUnsupported;
    if (!find_keybag_const(reg, handle)) return kMinimalSepStatusInvalidParam;
    if (blobLen <= MINIMAL_SEP_BLOB_HDR_V2_SIZE) return kMinimalSepStatusInvalidParam;
    if (blob[0] != 'M' || blob[1] != 'S' || blob[2] != 'E' || blob[3] != '2') {
        return kMinimalSepStatusInvalidParam;
    }

    int32_t blobHandle = (int32_t)get_le32(blob + 4);
    uint32_t plainLen = get_le32(blob + 8);
    if (blobHandle != handle) {
        return kMinimalSepStatusBadSecret;
    }
    if (plainLen == 0u || plainLen > MINIMAL_SEP_MAX_BLOB_LEN ||
        blobLen != MINIMAL_SEP_BLOB_HDR_V2_SIZE + (size_t)plainLen ||
        outCap < (size_t)plainLen) {
        return kMinimalSepStatusInvalidParam;
    }

    uint8_t expectedTag[32];
    hmac_sha256(reg->rootKey, MINIMAL_SEP_ROOT_KEY_LEN,
                blob, 28u,
                blob + MINIMAL_SEP_BLOB_HDR_V2_SIZE, plainLen,
                expectedTag);
    int ok = ct_memeq(expectedTag, blob + 28u, sizeof(expectedTag));
    secure_zero(expectedTag, sizeof(expectedTag));
    if (!ok) {
        return kMinimalSepStatusBadSecret;
    }

    keystream_xor_v2(reg->rootKey, handle, blob + 12,
                     blob + MINIMAL_SEP_BLOB_HDR_V2_SIZE, outPlain, plainLen);
    *outLen = plainLen;
    return kMinimalSepStatusSuccess;
}

/* ---------------- ACM Deep Link & Automatic Degradation ---------------- */
static MinimalSepAcmLinkMode eval_acm_link_mode(const MinimalSepAcmBridgeOps *ops,
                                                void *ctx,
                                                uint32_t allowLink) {
    if (allowLink == 0u || !ops) {
        return kMinimalSepAcmLinkStandalone;
    }
    if (ops->isReady && ops->isReady(ctx) != 0) {
        return kMinimalSepAcmLinkLinked;
    }
    return kMinimalSepAcmLinkDegraded;
}

void minimal_sep_set_acm_bridge(MinimalSepRegistry *reg,
                                const MinimalSepAcmBridgeOps *ops,
                                void *ctx,
                                uint32_t allowLink) {
    if (!reg) return;
    reg->acmBridge = ops;
    reg->acmBridgeCtx = ctx;
    reg->acmLinkPolicy = allowLink ? 1u : 0u;
}

MinimalSepAcmLinkMode minimal_sep_get_acm_link_mode(const MinimalSepRegistry *reg) {
    if (!reg) return kMinimalSepAcmLinkStandalone;
    return eval_acm_link_mode(reg->acmBridge, reg->acmBridgeCtx, reg->acmLinkPolicy);
}

const char *minimal_sep_acm_link_name(MinimalSepAcmLinkMode mode) {
    switch (mode) {
    case kMinimalSepAcmLinkLinked:   return "linked";
    case kMinimalSepAcmLinkDegraded: return "degraded";
    default:                         return "standalone";
    }
}

int minimal_sep_parse_aks_verify_packed(const uint8_t *buf,
                                        size_t size,
                                        size_t *passOffOut,
                                        size_t *passLenOut,
                                        size_t *acmOffOut,
                                        size_t *acmLenOut) {
    if (acmOffOut) *acmOffOut = 0u;
    if (acmLenOut) *acmLenOut = 0u;
    if (!buf || !passOffOut || !passLenOut || size < 8u) {
        return 0;
    }
    uint32_t count = get_le32(buf);
    uint32_t passLen = get_le32(buf + 4u);
    if (count < 1u || count > 4u || passLen > MINIMAL_SEP_MAX_SECRET_LEN ||
        (size_t)passLen > size - 8u) {
        return 0;
    }
    if (count >= 2u) {
        size_t slot0Padded = ((size_t)passLen + 3u) & ~(size_t)3u;
        size_t slot1Hdr = 8u + slot0Padded;
        if (slot1Hdr > size || size - slot1Hdr < 4u) {
            return 0;
        }
        uint32_t acmLen = get_le32(buf + slot1Hdr);
        if (acmLen > 256u || (size_t)acmLen > size - (slot1Hdr + 4u)) {
            return 0;
        }
        if (acmLen > 0u) {
            if (acmOffOut) *acmOffOut = slot1Hdr + 4u;
            if (acmLenOut) *acmLenOut = (size_t)acmLen;
        }
    }
    *passOffOut = 8u;
    *passLenOut = (size_t)passLen;
    return 1;
}

void minimal_sep_wipe_aks_prepared(MinimalSepAksPrepared *prep) {
    if (!prep) return;
    secure_zero(prep, sizeof(*prep));
}

static int is_acm_magic_handle(const uint8_t *p, size_t len) {
    static const uint8_t kAcmMagic[8] = { 'U', 'K', 'E', 'A', 'C', 'M', 0x01u, 0x00u };
    return (p && len >= 16u && len <= 64u && memcmp(p, kAcmMagic, sizeof(kAcmMagic)) == 0);
}

int32_t minimal_sep_prepare_aks_secret(const MinimalSepAcmBridgeOps *acmOps,
                                       void *acmCtx,
                                       uint32_t allowLink,
                                       uint32_t isAcm,
                                       const uint8_t *rawIn,
                                       size_t rawLen,
                                       MinimalSepAksPrepared *outPrep) {
    if (!outPrep) return kMinimalSepStatusInvalidParam;
    memset(outPrep, 0, sizeof(*outPrep));
    outPrep->isAcm = isAcm ? 1u : 0u;
    outPrep->linkMode = eval_acm_link_mode(acmOps, acmCtx, allowLink);

    if (rawLen > 0u && !rawIn) {
        return kMinimalSepStatusInvalidParam;
    }

    size_t slot0Off = 0u, slot0Len = 0u;
    size_t slot1Off = 0u, slot1Len = 0u;
    const uint8_t *payloadPtr = NULL;
    size_t payloadLen = 0u;
    int slot0IsAcm = 0;
    int slot1IsAcm = 0;

    if (rawLen > 0u) {
        if (minimal_sep_parse_aks_verify_packed(rawIn, rawLen, &slot0Off, &slot0Len,
                                                &slot1Off, &slot1Len)) {
            payloadPtr = rawIn + slot0Off;
            payloadLen = slot0Len;
            slot0IsAcm = is_acm_magic_handle(payloadPtr, payloadLen);
            if (slot1Len >= 16u && slot1Len <= 64u) {
                const uint8_t *s1Ptr = rawIn + slot1Off;
                slot1IsAcm = is_acm_magic_handle(s1Ptr, slot1Len);
                memcpy(outPrep->attachHandle, s1Ptr, 16u);
                outPrep->hasAttachHandle = 1u;
            }
        } else if (!isAcm && rawLen <= MINIMAL_SEP_MAX_SECRET_LEN) {
            /* Direct plaintext secret (non-packed caller). */
            payloadPtr = rawIn;
            payloadLen = rawLen;
        } else if (isAcm && rawLen >= 16u && rawLen <= 64u) {
            /* Direct 16B..64B ACM externalized handle (first 16B = handle id). */
            payloadPtr = rawIn;
            payloadLen = 16u;
            slot0IsAcm = is_acm_magic_handle(payloadPtr, rawLen);
        } else {
            return kMinimalSepStatusInvalidParam;
        }
    }

    if (isAcm) {
        /*
         * Strict ACM vs plaintext dispatch (never hash a UKEACM handle as plaintext):
         *   1. If slot0 carries UKEACM magic -> resolve passphrase from ACM(slot0).
         *   2. Else if slot1 carries UKEACM magic -> try ACM(slot1) first; if slot1 has
         *      no stored passphrase yet and slot0 is non-empty plaintext, fall back to
         *      verifying slot0 directly and attaching it to slot1 on success.
         *   3. Else if linked and slot0 is 16..64B (non-UKEACM test handle) with no
         *      attach handle -> resolve from ACM(slot0).
         */
        if (slot0IsAcm) {
            if (outPrep->linkMode == kMinimalSepAcmLinkLinked &&
                acmOps && acmOps->copyPassphrase) {
                size_t resolvedLen = 0u;
                int32_t crc = acmOps->copyPassphrase(acmCtx, payloadPtr,
                                                     outPrep->secret,
                                                     sizeof(outPrep->secret),
                                                     &resolvedLen);
                if ((crc != 0 || resolvedLen == 0u) && slot1IsAcm && outPrep->hasAttachHandle) {
                    resolvedLen = 0u;
                    crc = acmOps->copyPassphrase(acmCtx, outPrep->attachHandle,
                                                 outPrep->secret,
                                                 sizeof(outPrep->secret),
                                                 &resolvedLen);
                }
                if (crc == 0 && resolvedLen > 0u && resolvedLen <= MINIMAL_SEP_MAX_SECRET_LEN) {
                    outPrep->secretLen = resolvedLen;
                    outPrep->acmResolved = 1u;
                } else {
                    secure_zero(outPrep->secret, sizeof(outPrep->secret));
                    outPrep->secretLen = 0u;
                    outPrep->acmResolved = 0u;
                }
            } else {
                outPrep->usedFallback = 1u;
            }
            return kMinimalSepStatusSuccess;
        }

        if (slot1IsAcm) {
            if (outPrep->linkMode == kMinimalSepAcmLinkLinked &&
                acmOps && acmOps->copyPassphrase) {
                size_t resolvedLen = 0u;
                int32_t crc = acmOps->copyPassphrase(acmCtx, outPrep->attachHandle,
                                                     outPrep->secret,
                                                     sizeof(outPrep->secret),
                                                     &resolvedLen);
                if (crc == 0 && resolvedLen > 0u && resolvedLen <= MINIMAL_SEP_MAX_SECRET_LEN) {
                    outPrep->secretLen = resolvedLen;
                    outPrep->acmResolved = 1u;
                    return kMinimalSepStatusSuccess;
                }
                secure_zero(outPrep->secret, sizeof(outPrep->secret));
                outPrep->secretLen = 0u;
            }
            if (payloadPtr && payloadLen > 0u && payloadLen <= MINIMAL_SEP_MAX_SECRET_LEN) {
                outPrep->isAcm = 0u;
                memcpy(outPrep->secret, payloadPtr, payloadLen);
                outPrep->secretLen = payloadLen;
                return kMinimalSepStatusSuccess;
            }
            if (outPrep->linkMode != kMinimalSepAcmLinkLinked) {
                outPrep->usedFallback = 1u;
            }
            return kMinimalSepStatusSuccess;
        }

        if (outPrep->hasAttachHandle && payloadPtr &&
            payloadLen > 0u && payloadLen <= MINIMAL_SEP_MAX_SECRET_LEN) {
            outPrep->isAcm = 0u;
            memcpy(outPrep->secret, payloadPtr, payloadLen);
            outPrep->secretLen = payloadLen;
            return kMinimalSepStatusSuccess;
        }

        if (outPrep->linkMode == kMinimalSepAcmLinkLinked) {
            if (payloadLen >= 16u && payloadLen <= 64u && payloadPtr &&
                acmOps && acmOps->copyPassphrase) {
                size_t resolvedLen = 0u;
                int32_t crc = acmOps->copyPassphrase(acmCtx, payloadPtr,
                                                     outPrep->secret,
                                                     sizeof(outPrep->secret),
                                                     &resolvedLen);
                if (crc == 0 && resolvedLen > 0u && resolvedLen <= MINIMAL_SEP_MAX_SECRET_LEN) {
                    outPrep->secretLen = resolvedLen;
                    outPrep->acmResolved = 1u;
                } else {
                    secure_zero(outPrep->secret, sizeof(outPrep->secret));
                    outPrep->secretLen = 0u;
                    outPrep->acmResolved = 0u;
                }
            }
        } else {
            /* Automatic degradation: ACM not linked/ready; NEVER hash raw handle bytes. */
            outPrep->usedFallback = 1u;
        }
        return kMinimalSepStatusSuccess;
    }

    if (payloadLen > MINIMAL_SEP_MAX_SECRET_LEN) {
        return kMinimalSepStatusInvalidParam;
    }
    if (payloadLen > 0u && payloadPtr) {
        memcpy(outPrep->secret, payloadPtr, payloadLen);
        outPrep->secretLen = payloadLen;
    }
    return kMinimalSepStatusSuccess;
}

int32_t minimal_sep_commit_aks_verify(MinimalSepRegistry *reg,
                                      int32_t handle,
                                      uint32_t aksLockState,
                                      const MinimalSepAksPrepared *prep,
                                      uint64_t nowSec,
                                      uint8_t *outShouldAttach) {
    if (outShouldAttach) *outShouldAttach = 0u;
    if (!reg || !prep) return kMinimalSepStatusInvalidParam;
    if (!reg->rootKeyReady || reg->mode < 3u) return kMinimalSepStatusUnsupported;

    /* Normalize macOS negative session handle (-3) to keybag 3 if needed. */
    int32_t normHandle = (handle == -3) ? kMinimalSepKeybagSession : handle;
    const MinimalSepKeybagSlot *slot = find_keybag_const(reg, normHandle);

    if (prep->isAcm && prep->acmResolved) {
        reg->acmResolveHits++;
    } else if (prep->isAcm && prep->usedFallback) {
        reg->acmFallbackHits++;
    }

    if (slot && slot->configured) {
        /* Enrolled local keybag: strict Fail-Closed verification. */
        if (prep->isAcm && !prep->acmResolved) {
            /*
             * Either ACM handle missed or SEP is in standalone/degraded mode:
             * fail closed with LOCKED (0 strikes, never hash raw handle bytes).
             */
            return kMinimalSepStatusLocked;
        }
        if (prep->secretLen == 0u) {
            return kMinimalSepStatusBadSecret;
        }
        MinimalSepSecretReq req;
        memset(&req, 0, sizeof(req));
        req.handle = normHandle;
        req.secretLen = (uint32_t)prep->secretLen;
        memcpy(req.secret, prep->secret, prep->secretLen);

        MinimalSepVerifyResp resp;
        int32_t vrc = minimal_sep_verify_secret(reg, &req, nowSec, &resp);
        secure_zero(&req, sizeof(req));
        if (vrc == kMinimalSepStatusSuccess &&
            prep->linkMode == kMinimalSepAcmLinkLinked &&
            prep->hasAttachHandle && prep->secretLen > 0u && outShouldAttach) {
            *outShouldAttach = 1u;
        }
        return vrc;
    }

    /*
     * No local keybag secret enrolled and AKS lock state is disabled (aks-sls=3,
     * matching MiniAppleKeyStore's passwordless prep==1 path): succeed cleanly in
     * both linked and auto-degraded/standalone modes.
     */
    if (aksLockState == 3u) {
        if (prep->linkMode == kMinimalSepAcmLinkLinked &&
            prep->hasAttachHandle && prep->secretLen > 0u && outShouldAttach) {
            *outShouldAttach = 1u;
        }
        return kMinimalSepStatusSuccess;
    }

    return kMinimalSepStatusUnsupported;
}

int32_t minimal_sep_finish_aks_attach(const MinimalSepAcmBridgeOps *acmOps,
                                      void *acmCtx,
                                      const MinimalSepAksPrepared *prep) {
    if (!acmOps || !acmOps->attachVerifiedPassphrase || !prep) {
        return kMinimalSepStatusUnsupported;
    }
    if (prep->linkMode != kMinimalSepAcmLinkLinked ||
        !prep->hasAttachHandle || prep->secretLen == 0u) {
        return kMinimalSepStatusUnsupported;
    }
    return acmOps->attachVerifiedPassphrase(acmCtx, prep->attachHandle,
                                            prep->secret, prep->secretLen);
}

int32_t minimal_sep_verify_aks_password(MinimalSepRegistry *reg,
                                        int32_t handle,
                                        uint32_t aksLockState,
                                        uint32_t isAcm,
                                        const uint8_t *rawIn,
                                        size_t rawLen,
                                        uint64_t nowSec,
                                        MinimalSepAcmLinkMode *outLinkMode,
                                        uint8_t *outUsedFallback) {
    if (outLinkMode) *outLinkMode = kMinimalSepAcmLinkStandalone;
    if (outUsedFallback) *outUsedFallback = 0u;
    if (!reg) return kMinimalSepStatusInvalidParam;

    MinimalSepAksPrepared prep;
    int32_t prc = minimal_sep_prepare_aks_secret(reg->acmBridge, reg->acmBridgeCtx,
                                                 reg->acmLinkPolicy, isAcm,
                                                 rawIn, rawLen, &prep);
    if (outLinkMode) *outLinkMode = prep.linkMode;
    if (outUsedFallback) *outUsedFallback = prep.usedFallback;
    if (prc != kMinimalSepStatusSuccess) {
        minimal_sep_wipe_aks_prepared(&prep);
        return prc;
    }

    uint8_t shouldAttach = 0u;
    int32_t vrc = minimal_sep_commit_aks_verify(reg, handle, aksLockState, &prep,
                                                nowSec, &shouldAttach);
    if (vrc == kMinimalSepStatusSuccess && shouldAttach) {
        if (minimal_sep_finish_aks_attach(reg->acmBridge, reg->acmBridgeCtx, &prep) == 0) {
            reg->acmAttachHits++;
        }
    }
    minimal_sep_wipe_aks_prepared(&prep);
    return vrc;
}
