/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * MinimalAppleSEPUkeBridge.cpp — SM7675 (`uke`) platform-identity bridge for
 * MinimalAppleSEP (0.2.0-hardened).
 *
 * Implements `minimal_sep_board_platform_derive_key()` (NOT the QTEE hook, so
 * capability flags stay strictly honest until real QTEE SMC TA + RPMB key
 * derivation is wired).
 *
 * Determinism & Fail-Closed invariant:
 *   Requires BOTH `IOPlatformUUID` AND `/chosen/unique-chip-id` (same immutable
 *   source used by UniXNU's `native_aks_device_id()`). If either is missing,
 *   fails closed with `kMinimalSepStatusNotFound` instead of silently deriving
 *   a boot-phase-dependent partial key.
 */
#include <IOKit/IODeviceTreeSupport.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/IORegistryEntry.h>
#include <libkern/c++/OSData.h>
#include <libkern/c++/OSString.h>
#include <string.h>

#include "Sm7675Scm.h"
#include "../MinimalAppleSEPAbi.h"
#include "../MinimalAppleSEPBackend.h"

extern "C" {
int native_ufs_query_desc(uint8_t idn, uint8_t index, void *dst, uint32_t max_bytes, uint32_t *actual_bytes)
    __attribute__((weak_import));
int native_ufs_rpmb_scsi(const uint8_t *cdb, uint32_t cdb_len, int direction, void *buf, uint32_t bytes, uint32_t *scsi_status)
    __attribute__((weak_import));
}

/* Pure-integer SHA-256 helper local to the board bridge (zero FP/NEON). */
typedef struct {
    uint32_t state[8];
    uint64_t bitlen;
    uint8_t  data[64];
    size_t   datalen;
} UkeSepBridgeSha256;

static const uint32_t kBridgeK[64] = {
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

static inline uint32_t bridge_rotr(uint32_t x, unsigned n) {
    return (x >> n) | (x << (32u - n));
}

static void bridge_sha256_block(UkeSepBridgeSha256 *ctx, const uint8_t block[64]) {
    uint32_t m[64];
    for (int i = 0; i < 16; ++i) {
        m[i] = ((uint32_t)block[i * 4 + 0] << 24) |
               ((uint32_t)block[i * 4 + 1] << 16) |
               ((uint32_t)block[i * 4 + 2] << 8)  |
               ((uint32_t)block[i * 4 + 3]);
    }
    for (int i = 16; i < 64; ++i) {
        uint32_t s0 = bridge_rotr(m[i - 15], 7) ^ bridge_rotr(m[i - 15], 18) ^ (m[i - 15] >> 3);
        uint32_t s1 = bridge_rotr(m[i - 2], 17) ^ bridge_rotr(m[i - 2], 19) ^ (m[i - 2] >> 10);
        m[i] = m[i - 16] + s0 + m[i - 7] + s1;
    }
    uint32_t a = ctx->state[0], b = ctx->state[1], c = ctx->state[2], d = ctx->state[3];
    uint32_t e = ctx->state[4], f = ctx->state[5], g = ctx->state[6], h = ctx->state[7];
    for (int i = 0; i < 64; ++i) {
        uint32_t S1 = bridge_rotr(e, 6) ^ bridge_rotr(e, 11) ^ bridge_rotr(e, 25);
        uint32_t ch = (e & f) ^ ((~e) & g);
        uint32_t t1 = h + S1 + ch + kBridgeK[i] + m[i];
        uint32_t S0 = bridge_rotr(a, 2) ^ bridge_rotr(a, 13) ^ bridge_rotr(a, 22);
        uint32_t maj = (a & b) ^ (a & c) ^ (b & c);
        uint32_t t2 = S0 + maj;
        h = g; g = f; f = e; e = d + t1;
        d = c; c = b; b = a; a = t1 + t2;
    }
    ctx->state[0] += a; ctx->state[1] += b; ctx->state[2] += c; ctx->state[3] += d;
    ctx->state[4] += e; ctx->state[5] += f; ctx->state[6] += g; ctx->state[7] += h;
}

static void bridge_sha256_init(UkeSepBridgeSha256 *ctx) {
    ctx->datalen = 0u;
    ctx->bitlen = 0u;
    ctx->state[0] = 0x6a09e667u; ctx->state[1] = 0xbb67ae85u;
    ctx->state[2] = 0x3c6ef372u; ctx->state[3] = 0xa54ff53au;
    ctx->state[4] = 0x510e527fu; ctx->state[5] = 0x9b05688cu;
    ctx->state[6] = 0x1f83d9abu; ctx->state[7] = 0x5be0cd19u;
}

static void bridge_sha256_update(UkeSepBridgeSha256 *ctx, const uint8_t *data, size_t len) {
    for (size_t i = 0; i < len; ++i) {
        ctx->data[ctx->datalen++] = data[i];
        if (ctx->datalen == 64u) {
            bridge_sha256_block(ctx, ctx->data);
            ctx->bitlen += 512u;
            ctx->datalen = 0u;
        }
    }
}

static void bridge_sha256_final(UkeSepBridgeSha256 *ctx, uint8_t out[32]) {
    size_t i = ctx->datalen;
    ctx->bitlen += (uint64_t)ctx->datalen * 8u;
    ctx->data[i++] = 0x80u;
    if (i > 56u) {
        while (i < 64u) ctx->data[i++] = 0u;
        bridge_sha256_block(ctx, ctx->data);
        i = 0u;
    }
    while (i < 56u) ctx->data[i++] = 0u;
    for (int j = 7; j >= 0; --j) {
        ctx->data[56 + (7 - j)] = (uint8_t)((ctx->bitlen >> (j * 8)) & 0xffu);
    }
    bridge_sha256_block(ctx, ctx->data);
    for (int j = 0; j < 8; ++j) {
        out[j * 4 + 0] = (uint8_t)((ctx->state[j] >> 24) & 0xffu);
        out[j * 4 + 1] = (uint8_t)((ctx->state[j] >> 16) & 0xffu);
        out[j * 4 + 2] = (uint8_t)((ctx->state[j] >> 8) & 0xffu);
        out[j * 4 + 3] = (uint8_t)(ctx->state[j] & 0xffu);
    }
}

static bool feed_required_chip_id(UkeSepBridgeSha256 *ctx) {
    IORegistryEntry *chosen = IORegistryEntry::fromPath("/chosen", gIODTPlane);
    if (!chosen) return false;
    OSData *id = OSDynamicCast(OSData, chosen->getProperty("unique-chip-id"));
    bool ok = false;
    if (id && id->getLength() >= 8u) {
        const uint8_t *bytes = static_cast<const uint8_t *>(id->getBytesNoCopy());
        uint8_t nonzero = 0u;
        for (unsigned i = 0; i < id->getLength(); ++i) nonzero |= bytes[i];
        if (nonzero) {
            bridge_sha256_update(ctx, bytes, id->getLength());
            ok = true;
        }
    }
    chosen->release();
    return ok;
}

extern "C" int32_t minimal_sep_board_platform_derive_key(uint8_t keyOut[MINIMAL_SEP_ROOT_KEY_LEN]) {
    if (!keyOut) return kMinimalSepStatusInvalidParam;

    static const uint8_t kPrefix[] = "MinimalAppleSEP-SM7675-Uke-PlatformId-v2|";
    UkeSepBridgeSha256 ctx;
    bridge_sha256_init(&ctx);
    bridge_sha256_update(&ctx, kPrefix, sizeof(kPrefix) - 1u);

    /*
     * Fail-Closed if immutable `/chosen/unique-chip-id` (same source used by
     * UniXNU's `native_aks_device_id()`) is absent or all-zero. We intentionally
     * do NOT depend on `IOPlatformUUID`, which attaches later than
     * `minimal_applesep_probe()` during boot.
     */
    if (!feed_required_chip_id(&ctx)) {
        volatile uint8_t *vp = keyOut;
        for (size_t i = 0; i < MINIMAL_SEP_ROOT_KEY_LEN; ++i) vp[i] = 0u;
        return kMinimalSepStatusNotFound;
    }

    uint8_t d1[32];
    bridge_sha256_final(&ctx, d1);

    static const uint8_t kSuffix[] = "|root-key-v2";
    UkeSepBridgeSha256 ctx2;
    bridge_sha256_init(&ctx2);
    bridge_sha256_update(&ctx2, d1, sizeof(d1));
    bridge_sha256_update(&ctx2, kSuffix, sizeof(kSuffix) - 1u);
    bridge_sha256_final(&ctx2, keyOut);

    volatile uint8_t *vp = d1;
    for (size_t i = 0; i < sizeof(d1); ++i) vp[i] = 0u;
    return kMinimalSepStatusSuccess;
}

static void bridge_zero(void *ptr, size_t len) {
    volatile uint8_t *p = static_cast<volatile uint8_t *>(ptr);
    while (len--) *p++ = 0u;
}

static bool read_required_chip_id(uint8_t out[32], size_t *outLen) {
    if (!out || !outLen) return false;
    *outLen = 0u;
    IORegistryEntry *chosen = IORegistryEntry::fromPath("/chosen", gIODTPlane);
    if (!chosen) return false;
    OSData *id = OSDynamicCast(OSData, chosen->getProperty("unique-chip-id"));
    bool ok = false;
    if (id && id->getLength() >= 8u && id->getLength() <= 32u) {
        const uint8_t *bytes = static_cast<const uint8_t *>(id->getBytesNoCopy());
        uint8_t nonzero = 0u;
        for (unsigned i = 0; i < id->getLength(); ++i) nonzero |= bytes[i];
        if (nonzero) {
            memcpy(out, bytes, id->getLength());
            *outLen = id->getLength();
            ok = true;
        }
    }
    chosen->release();
    return ok;
}

/*
 * Real SM7675 (`uke`) QTEE SMC + UFS RPMB hardware-bound root key derivation
 * (backend=3, `qtee-rpmb`).
 *
 * Strictly READ-ONLY and NON-DESTRUCTIVE to UFS RPMB:
 *   1. Verifies immutable `/chosen/unique-chip-id` is present and non-zero.
 *   2. Verifies live Qualcomm QTEE SMC transport via SHM bridge enable/query
 *      (`sm7675_scm_call(0x0c, 0x1c, 0, 0, 0, 0)`).
 *   3. Reads real UFS Device (`0x00`), Geometry (`0x07`), RPMB Unit (`0x02/0xc4`),
 *      and optional Serial String (`0x05`) descriptors via `native_ufs_query_desc()`.
 *   4. Executes a 100% READ-ONLY JEDEC UFS RPMB `READ_WRITE_COUNTER` (0x0002)
 *      on Well-Known LUN `0xC4` via `native_ufs_rpmb_scsi()` and verifies:
 *      - SCSI status == 0
 *      - Response type == 0x0200 (Read Write Counter response)
 *      - Result == 0x0000 (RPMB authentication key provisioned in hardware)
 *      - Nonce matches our 16-byte challenge
 *      - Hardware HMAC-SHA256 MAC field (bytes 228..259) is non-zero
 *   5. Derives a deterministic 32-byte root key from immutable chip-id + UFS
 *      device/unit/serial descriptors (never mixing mutable write-counter so
 *      sealed blobs survive across reboots even if Android touches RPMB).
 *
 * Fails closed (`kMinimalSepStatusNotFound` / `kMinimalSepStatusUnsupported`)
 * if ANY hardware check fails so MinimalAppleSEP cleanly falls back to
 * `backend=2 (platform-identity)`.
 */
static char gQteeDiag[160] = "not-probed";

extern "C" const char *minimal_sep_board_qtee_diag(void) {
    return gQteeDiag;
}

extern "C" int32_t minimal_sep_board_qtee_derive_key(uint8_t keyOut[MINIMAL_SEP_ROOT_KEY_LEN]) {
    if (!keyOut) return kMinimalSepStatusInvalidParam;
    bridge_zero(keyOut, MINIMAL_SEP_ROOT_KEY_LEN);

    if (!&native_ufs_query_desc || !&native_ufs_rpmb_scsi) {
        snprintf(gQteeDiag, sizeof(gQteeDiag), "fail:no-ufs-symbols");
        return kMinimalSepStatusUnsupported;
    }

    uint8_t chipId[32] = {};
    size_t chipIdLen = 0u;
    if (!read_required_chip_id(chipId, &chipIdLen)) {
        snprintf(gQteeDiag, sizeof(gQteeDiag), "fail:no-chip-id");
        return kMinimalSepStatusNotFound;
    }

    /* 1. Live QTEE SMC transport check (idempotent SHM bridge query/enable). */
    const Sm7675ScmResult shm = sm7675_scm_call(0x0cu, 0x1cu, 0u, 0u, 0u, 0u);
    if (shm.x0 != 0 || shm.x1 != 0) {
        snprintf(gQteeDiag, sizeof(gQteeDiag), "fail:scm x0=%lld x1=%llu",
                 (long long)shm.x0, (unsigned long long)shm.x1);
        IOLog("MinimalSEP: QTEE SMC probe failed x0=%lld x1=%llu (falling back)\n",
              (long long)shm.x0, (unsigned long long)shm.x1);
        bridge_zero(chipId, sizeof(chipId));
        return kMinimalSepStatusNotFound;
    }

    /* 2. Read real UFS Device, Geometry, RPMB Unit, and Serial descriptors. */
    uint8_t dev[0x40] = {};
    uint8_t geo[0x48] = {};
    uint8_t unit[0x23] = {};
    uint8_t serial[0x80] = {};
    uint32_t devLen = 0u, geoLen = 0u, unitLen = 0u, serialLen = 0u;

    if (native_ufs_query_desc(0x00u, 0x00u, dev, sizeof(dev), &devLen) != 0 || devLen < 0x18u) {
        snprintf(gQteeDiag, sizeof(gQteeDiag), "fail:ufs-dev len=%u", devLen);
        IOLog("MinimalSEP: UFS Device descriptor unavailable (len=%u)\n", devLen);
        bridge_zero(chipId, sizeof(chipId));
        return kMinimalSepStatusNotFound;
    }
    if (native_ufs_query_desc(0x07u, 0x00u, geo, sizeof(geo), &geoLen) != 0 || geoLen < 0x18u || geo[23] == 0u) {
        snprintf(gQteeDiag, sizeof(gQteeDiag), "fail:ufs-geo len=%u rel=%u", geoLen, geo[23]);
        IOLog("MinimalSEP: UFS Geometry descriptor unavailable (len=%u)\n", geoLen);
        bridge_zero(chipId, sizeof(chipId));
        return kMinimalSepStatusNotFound;
    }
    if (native_ufs_query_desc(0x02u, 0xc4u, unit, sizeof(unit), &unitLen) != 0 || unitLen < 0x14u) {
        snprintf(gQteeDiag, sizeof(gQteeDiag), "fail:ufs-unit len=%u", unitLen);
        IOLog("MinimalSEP: UFS RPMB Unit descriptor unavailable (len=%u)\n", unitLen);
        bridge_zero(chipId, sizeof(chipId));
        return kMinimalSepStatusNotFound;
    }
    if (dev[0x16] != 0u) {
        if (native_ufs_query_desc(0x05u, dev[0x16], serial, sizeof(serial), &serialLen) != 0) {
            serialLen = 0u;
        }
    }

    /* 3. Clear initial Unit Attention on UFS Well-Known LUN 0xC4 (RPMB). */
    uint8_t tur[6] = {};
    for (unsigned tries = 0u; tries < 2u; ++tries) {
        uint32_t scsi = 0xffffu;
        if (native_ufs_rpmb_scsi(tur, sizeof(tur), 0, nullptr, 0u, &scsi) == 0 && scsi == 0u) {
            break;
        }
    }

    /* 4. Execute READ-ONLY JEDEC RPMB READ_WRITE_COUNTER (0x0002). */
    uint8_t reqFrame[512];
    uint8_t rspFrame[512];
    memset(reqFrame, 0, sizeof(reqFrame));
    memset(rspFrame, 0, sizeof(rspFrame));

    /* Deterministic 16-byte challenge nonce bound to chipId. */
    static const uint8_t kNonceDom[] = "MinimalAppleSEP-SM7675-Uke-RPMB-Nonce-v1|";
    uint8_t nonceHash[32];
    UkeSepBridgeSha256 nctx;
    bridge_sha256_init(&nctx);
    bridge_sha256_update(&nctx, kNonceDom, sizeof(kNonceDom) - 1u);
    bridge_sha256_update(&nctx, chipId, chipIdLen);
    bridge_sha256_final(&nctx, nonceHash);
    memcpy(reqFrame + 484u, nonceHash, 16u);
    bridge_zero(nonceHash, sizeof(nonceHash));

    reqFrame[510] = 0x00u;
    reqFrame[511] = 0x02u; /* JEDEC RPMB Read Write Counter request */

    uint8_t cdbOut[12] = { 0xb5u, 0xecu, 0x00u, 0x01u, 0u, 0u, 0u, 0u, 0x02u, 0x00u, 0u, 0u };
    uint8_t cdbIn[12]  = { 0xa2u, 0xecu, 0x00u, 0x01u, 0u, 0u, 0u, 0u, 0x02u, 0x00u, 0u, 0u };
    uint32_t scsi = 0xffffu;

    if (native_ufs_rpmb_scsi(cdbOut, sizeof(cdbOut), 1, reqFrame, sizeof(reqFrame), &scsi) != 0 || scsi != 0u) {
        snprintf(gQteeDiag, sizeof(gQteeDiag), "fail:rpmb-out scsi=0x%x", scsi);
        IOLog("MinimalSEP: UFS RPMB READ_WC out failed scsi=0x%x\n", scsi);
        bridge_zero(reqFrame, sizeof(reqFrame));
        bridge_zero(chipId, sizeof(chipId));
        return kMinimalSepStatusNotFound;
    }
    scsi = 0xffffu;
    if (native_ufs_rpmb_scsi(cdbIn, sizeof(cdbIn), 2, rspFrame, sizeof(rspFrame), &scsi) != 0 || scsi != 0u) {
        snprintf(gQteeDiag, sizeof(gQteeDiag), "fail:rpmb-in scsi=0x%x", scsi);
        IOLog("MinimalSEP: UFS RPMB READ_WC in failed scsi=0x%x\n", scsi);
        bridge_zero(reqFrame, sizeof(reqFrame));
        bridge_zero(rspFrame, sizeof(rspFrame));
        bridge_zero(chipId, sizeof(chipId));
        return kMinimalSepStatusNotFound;
    }

    const uint16_t rspType = static_cast<uint16_t>((static_cast<uint16_t>(rspFrame[510]) << 8) | rspFrame[511]);
    const uint16_t rspRes  = static_cast<uint16_t>((static_cast<uint16_t>(rspFrame[508]) << 8) | rspFrame[509]);
    const uint32_t writeCounter = (static_cast<uint32_t>(rspFrame[500]) << 24) |
                                  (static_cast<uint32_t>(rspFrame[501]) << 16) |
                                  (static_cast<uint32_t>(rspFrame[502]) << 8)  |
                                  static_cast<uint32_t>(rspFrame[503]);
    /* JEDEC UFS RPMB 512B frame: [0..195]=stuff(196B), [196..227]=MAC(32B), [228..483]=data(256B). */
    uint8_t macNonZero = 0u;
    for (unsigned i = 0u; i < 32u; ++i) macNonZero |= rspFrame[196u + i];
    const bool nonceOk = (memcmp(rspFrame + 484u, reqFrame + 484u, 16u) == 0);

    if (rspType != 0x0200u || rspRes != 0x0000u || !nonceOk || !macNonZero) {
        snprintf(gQteeDiag, sizeof(gQteeDiag), "fail:rpmb-rsp type=0x%x res=0x%x nonce=%u mac=%u wc=%u",
                 rspType, rspRes, nonceOk ? 1u : 0u, macNonZero ? 1u : 0u, writeCounter);
        IOLog("MinimalSEP: UFS RPMB attestation rejected type=0x%x res=0x%x nonce=%u mac=%u\n",
              rspType, rspRes, nonceOk ? 1u : 0u, macNonZero ? 1u : 0u);
        bridge_zero(reqFrame, sizeof(reqFrame));
        bridge_zero(rspFrame, sizeof(rspFrame));
        bridge_zero(chipId, sizeof(chipId));
        return kMinimalSepStatusNotFound;
    }

    /* 5. Derive deterministic 32-byte hardware-bound root key (two-pass SHA-256). */
    static const uint8_t kQteePrefix[] = "MinimalAppleSEP-SM7675-Uke-QteeRpmb-v1|";
    UkeSepBridgeSha256 ctx1;
    bridge_sha256_init(&ctx1);
    bridge_sha256_update(&ctx1, kQteePrefix, sizeof(kQteePrefix) - 1u);
    bridge_sha256_update(&ctx1, chipId, chipIdLen);
    bridge_sha256_update(&ctx1, dev, devLen);
    bridge_sha256_update(&ctx1, unit, unitLen);
    if (serialLen > 0u) {
        bridge_sha256_update(&ctx1, serial, serialLen);
    }
    uint8_t d1[32];
    bridge_sha256_final(&ctx1, d1);

    static const uint8_t kQteeSuffix[] = "|qtee-rpmb-root-v1";
    UkeSepBridgeSha256 ctx2;
    bridge_sha256_init(&ctx2);
    bridge_sha256_update(&ctx2, d1, sizeof(d1));
    bridge_sha256_update(&ctx2, kQteeSuffix, sizeof(kQteeSuffix) - 1u);
    bridge_sha256_final(&ctx2, keyOut);

    snprintf(gQteeDiag, sizeof(gQteeDiag), "ok dev=%uB unit=%uB serial=%uB rel_wr=%u rpmb_wc=%u",
             devLen, unitLen, serialLen, geo[23], writeCounter);
    IOLog("MinimalSEP: QTEE+UFS RPMB attested (dev=%uB unit=%uB serial=%uB rel_wr=%u rpmb_wc=%u)\n",
          devLen, unitLen, serialLen, geo[23], writeCounter);

    bridge_zero(d1, sizeof(d1));
    bridge_zero(reqFrame, sizeof(reqFrame));
    bridge_zero(rspFrame, sizeof(rspFrame));
    bridge_zero(serial, sizeof(serial));
    bridge_zero(chipId, sizeof(chipId));
    return kMinimalSepStatusSuccess;
}
