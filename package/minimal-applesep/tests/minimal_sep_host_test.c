/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * minimal_sep_host_test.c — Host regression tests for MinimalAppleSEPRegistry (0.2.0-hardened).
 *
 * Covers all security audit findings (S-P0-3, S-P1-1, S-P1-2, S-P1-4, S-P1-5, S-P2-1).
 *
 * Build & run:
 *   cc -Wall -Wextra -Werror -O2 -I.. ../MinimalAppleSEPRegistry.c minimal_sep_host_test.c -o /tmp/minimal_sep_test && /tmp/minimal_sep_test
 */
#include <assert.h>
#include <stdio.h>
#include <string.h>

#include "MinimalAppleSEPRegistry.h"

static void test_qtee_and_platform_fail_closed_without_hooks(void) {
    MinimalSepRegistry reg;
    assert(minimal_sep_registry_init(&reg, 3u, minimal_sep_qtee_backend(), NULL) == kMinimalSepStatusUnsupported);
    assert(reg.rootKeyReady == 0u);
    assert(minimal_sep_registry_init(&reg, 3u, minimal_sep_platform_backend(), NULL) == kMinimalSepStatusUnsupported);
    assert(reg.rootKeyReady == 0u);
    printf("[PASS] test_qtee_and_platform_fail_closed_without_hooks\n");
}

static void test_audit_only_mode_fail_closed(void) {
    MinimalSepRegistry reg;
    assert(minimal_sep_registry_init(&reg, 2u, minimal_sep_software_backend(), NULL) == kMinimalSepStatusSuccess);

    MinimalSepCapabilities caps;
    assert(minimal_sep_get_capabilities(&reg, &caps) == kMinimalSepStatusSuccess);
    assert(caps.abiVersion == MINIMAL_SEP_ABI_VERSION);
    assert(caps.mode == 2u);
    assert(caps.backendKind == kMinimalSepBackendSoftware);
    /* Software backend must NEVER claim QTEE or RPMB capabilities (S-P1-2). */
    assert((caps.capabilities & (kMinimalSepCapQteeTransport | kMinimalSepCapUfsRpmb)) == 0u);
    assert((caps.capabilities & kMinimalSepCapNonceSealing) != 0u);

    MinimalSepSecretReq req;
    memset(&req, 0, sizeof(req));
    req.handle = kMinimalSepKeybagSession;
    req.secretLen = 6u;
    memcpy(req.secret, "unixnu", 6u);
    assert(minimal_sep_set_secret(&reg, &req, 100u) == kMinimalSepStatusUnsupported);

    MinimalSepVerifyResp resp;
    assert(minimal_sep_verify_secret(&reg, &req, 100u, &resp) == kMinimalSepStatusUnsupported);
    minimal_sep_registry_destroy(&reg);
    printf("[PASS] test_audit_only_mode_fail_closed\n");
}

static void test_keybag3_lockout_rotation_and_expiry(void) {
    MinimalSepRegistry reg;
    uint8_t seed[16] = {1,2,3,4,5,6,7,8,9,10,11,12,13,14,15,16};
    assert(minimal_sep_registry_init(&reg, 3u, minimal_sep_software_backend(), seed) == kMinimalSepStatusSuccess);

    uint64_t now = 1000u;
    MinimalSepKeybagState st;
    assert(minimal_sep_get_keybag_state(&reg, kMinimalSepKeybagSession, now, &st) == kMinimalSepStatusSuccess);
    assert(st.configured == 0u && st.unlocked == 0u);

    /* Enroll keybag 3 secret */
    MinimalSepSecretReq req;
    memset(&req, 0, sizeof(req));
    req.handle = kMinimalSepKeybagSession;
    req.secretLen = 6u;
    memcpy(req.secret, "unixnu", 6u);
    assert(minimal_sep_set_secret(&reg, &req, now) == kMinimalSepStatusSuccess);
    assert(minimal_sep_get_keybag_state(&reg, kMinimalSepKeybagSession, now, &st) == kMinimalSepStatusSuccess);
    assert(st.configured == 1u && st.unlocked == 1u);

    /* Wrong verify MUST clear unlocked=0 (S-P1-4). */
    MinimalSepSecretReq bad = req;
    memcpy(bad.secret, "wrong!", 6u);
    MinimalSepVerifyResp resp;
    assert(minimal_sep_verify_secret(&reg, &bad, now, &resp) == kMinimalSepStatusBadSecret);
    assert(resp.verified == 0u && resp.failedCount == 1u);
    assert(minimal_sep_get_keybag_state(&reg, kMinimalSepKeybagSession, now, &st) == kMinimalSepStatusSuccess);
    assert(st.unlocked == 0u && st.failedCount == 1u);

    /* Correct verify unlocks and resets streak */
    assert(minimal_sep_verify_secret(&reg, &req, now, &resp) == kMinimalSepStatusSuccess);
    assert(resp.verified == 1u && resp.failedCount == 0u);

    /* Trigger lockout after 5 consecutive failures */
    for (uint32_t i = 0; i < MINIMAL_SEP_MAX_FAIL_STREAK; ++i) {
        assert(minimal_sep_verify_secret(&reg, &bad, now, &resp) == kMinimalSepStatusBadSecret);
    }
    assert(minimal_sep_verify_secret(&reg, &req, now + 10u, &resp) == kMinimalSepStatusLocked);
    assert(resp.backoffSec == MINIMAL_SEP_LOCKOUT_SECONDS - 10u);

    /* S-P0-3 regression: SetSecret rotation MUST ALSO be blocked during lockout! */
    MinimalSepSecretReq rotBad = bad;
    rotBad.newSecretLen = 8u;
    memcpy(rotBad.newSecret, "newpass!", 8u);
    assert(minimal_sep_set_secret(&reg, &rotBad, now + 20u) == kMinimalSepStatusLocked);
    assert(minimal_sep_get_keybag_state(&reg, kMinimalSepKeybagSession, now + 20u, &st) == kMinimalSepStatusSuccess);
    assert(st.unlocked == 0u && st.backoffSec == MINIMAL_SEP_LOCKOUT_SECONDS - 20u);

    /* After lockout expires, valid secret succeeds and rotation works */
    uint64_t afterLockout = now + MINIMAL_SEP_LOCKOUT_SECONDS;
    assert(minimal_sep_verify_secret(&reg, &req, afterLockout, &resp) == kMinimalSepStatusSuccess);
    assert(resp.verified == 1u && resp.failedCount == 0u && resp.backoffSec == 0u);

    req.newSecretLen = 8u;
    memcpy(req.newSecret, "newpass!", 8u);
    assert(minimal_sep_set_secret(&reg, &req, afterLockout) == kMinimalSepStatusSuccess);

    /* Old secret rejected, new secret accepted */
    assert(minimal_sep_verify_secret(&reg, &req, afterLockout, &resp) == kMinimalSepStatusBadSecret);
    MinimalSepSecretReq nextReq;
    memset(&nextReq, 0, sizeof(nextReq));
    nextReq.handle = kMinimalSepKeybagSession;
    nextReq.secretLen = 8u;
    memcpy(nextReq.secret, "newpass!", 8u);
    assert(minimal_sep_verify_secret(&reg, &nextReq, afterLockout, &resp) == kMinimalSepStatusSuccess);

    minimal_sep_registry_destroy(&reg);
    printf("[PASS] test_keybag3_lockout_rotation_and_expiry\n");
}

static void test_nonce_bound_blob_seal_unseal(void) {
    MinimalSepRegistry reg;
    uint8_t seed[16] = {9,8,7,6,5,4,3,2,1,0,1,2,3,4,5,6};
    assert(minimal_sep_registry_init(&reg, 3u, minimal_sep_software_backend(), seed) == kMinimalSepStatusSuccess);

    const char *msg = "keybag3-local-vault-payload";
    uint8_t blob1[256], blob2[256], plain[256];
    size_t blob1Len = 0u, blob2Len = 0u, plainLen = 0u;

    assert(minimal_sep_seal_blob(&reg, kMinimalSepKeybagSession, NULL,
                                 (const uint8_t *)msg, strlen(msg),
                                 blob1, sizeof(blob1), &blob1Len) == kMinimalSepStatusSuccess);
    assert(blob1Len == MINIMAL_SEP_BLOB_HDR_V2_SIZE + strlen(msg));

    /* S-P1-5 regression: sealing same plaintext twice MUST produce different ciphertext. */
    assert(minimal_sep_seal_blob(&reg, kMinimalSepKeybagSession, NULL,
                                 (const uint8_t *)msg, strlen(msg),
                                 blob2, sizeof(blob2), &blob2Len) == kMinimalSepStatusSuccess);
    assert(blob1Len == blob2Len);
    assert(memcmp(blob1, blob2, blob1Len) != 0);

    /* Unseal with matching handle succeeds */
    assert(minimal_sep_unseal_blob(&reg, kMinimalSepKeybagSession, blob1, blob1Len,
                                   plain, sizeof(plain), &plainLen) == kMinimalSepStatusSuccess);
    assert(plainLen == strlen(msg) && memcmp(plain, msg, plainLen) == 0);

    /* S-P1-5 regression: unsealing under a different keybag handle MUST fail! */
    assert(minimal_sep_unseal_blob(&reg, kMinimalSepKeybagSystem, blob1, blob1Len,
                                   plain, sizeof(plain), &plainLen) == kMinimalSepStatusBadSecret);

    /* Tampering with ciphertext or header handle must fail authentication */
    blob1[blob1Len - 1u] ^= 0x01u;
    assert(minimal_sep_unseal_blob(&reg, kMinimalSepKeybagSession, blob1, blob1Len,
                                   plain, sizeof(plain), &plainLen) == kMinimalSepStatusBadSecret);

    minimal_sep_registry_destroy(&reg);
    printf("[PASS] test_nonce_bound_blob_seal_unseal\n");
}

static void test_audit_selector_dedup(void) {
    MinimalSepRegistry reg;
    assert(minimal_sep_registry_init(&reg, 2u, minimal_sep_software_backend(), NULL) == kMinimalSepStatusSuccess);

    /* S-P2-1 regression: varying sizes for the same selector must NOT consume extra slots. */
    for (size_t sz = 1u; sz <= 20u; ++sz) {
        minimal_sep_audit_record(&reg, kMinimalSepSelSealBlob, sz, sz + 60u, 0);
    }
    assert(reg.auditCount == 1u);
    assert(reg.audit[0].hits == 20u);

    minimal_sep_audit_record(&reg, kMinimalSepSelVerifySecret, 264u, 16u, kMinimalSepStatusBadSecret);
    assert(reg.auditCount == 2u);

    char auditStr[256];
    assert(minimal_sep_format_audit(&reg, auditStr, sizeof(auditStr)) > 0u);
    assert(strstr(auditStr, "sel=5") != NULL && strstr(auditStr, "hits=20") != NULL);

    minimal_sep_registry_destroy(&reg);
    printf("[PASS] test_audit_selector_dedup\n");
}

/* ---------------- Deep Link (ACM <-> SEP) & Auto-Degradation Tests ---------------- */
typedef struct {
    int32_t ready;
    uint8_t handle[16];
    uint8_t secret[64];
    size_t  secretLen;
    uint8_t attached[64];
    size_t  attachedLen;
    uint32_t attachCalls;
} MockAcmState;

static int32_t mock_acm_is_ready(void *ctx) {
    return ctx ? ((MockAcmState *)ctx)->ready : 0;
}

static int32_t mock_acm_copy(void *ctx, const uint8_t handle[16],
                             uint8_t *outPass, size_t outCap, size_t *outLen) {
    MockAcmState *m = (MockAcmState *)ctx;
    if (!m || !m->ready || memcmp(handle, m->handle, 16u) != 0 || m->secretLen == 0u) {
        if (outLen) *outLen = 0u;
        return -3;
    }
    if (m->secretLen > outCap) return -1;
    memcpy(outPass, m->secret, m->secretLen);
    *outLen = m->secretLen;
    return 0;
}

static int32_t mock_acm_attach(void *ctx, const uint8_t handle[16],
                               const uint8_t *pass, size_t passLen) {
    MockAcmState *m = (MockAcmState *)ctx;
    if (!m || !m->ready || memcmp(handle, m->handle, 16u) != 0 || passLen > sizeof(m->attached)) {
        return -3;
    }
    memcpy(m->attached, pass, passLen);
    m->attachedLen = passLen;
    m->attachCalls++;
    return 0;
}

static const MinimalSepAcmBridgeOps kMockAcmOps = {
    .isReady = mock_acm_is_ready,
    .copyPassphrase = mock_acm_copy,
    .attachVerifiedPassphrase = mock_acm_attach
};

static size_t build_packed_2slot(uint8_t *out, const void *s0, uint32_t s0Len,
                                 const void *s1, uint32_t s1Len) {
    uint32_t count = s1 ? 2u : 1u;
    out[0] = (uint8_t)(count & 0xffu); out[1] = 0; out[2] = 0; out[3] = 0;
    out[4] = (uint8_t)(s0Len & 0xffu); out[5] = (uint8_t)((s0Len >> 8) & 0xffu);
    out[6] = 0; out[7] = 0;
    if (s0 && s0Len > 0u) memcpy(out + 8u, s0, s0Len);
    size_t pos = 8u + (((size_t)s0Len + 3u) & ~(size_t)3u);
    if (s1) {
        out[pos + 0] = (uint8_t)(s1Len & 0xffu); out[pos + 1] = (uint8_t)((s1Len >> 8) & 0xffu);
        out[pos + 2] = 0; out[pos + 3] = 0;
        memcpy(out + pos + 4u, s1, s1Len);
        pos += 4u + s1Len;
    }
    return pos;
}

static void test_acm_deep_link_and_attach(void) {
    MinimalSepRegistry reg;
    uint8_t seed[16] = {11,22,33,44,55,66,77,88,1,2,3,4,5,6,7,8};
    assert(minimal_sep_registry_init(&reg, 3u, minimal_sep_software_backend(), seed) == kMinimalSepStatusSuccess);

    MockAcmState acm;
    memset(&acm, 0, sizeof(acm));
    acm.ready = 1;
    memcpy(acm.handle, "UNXACM\x01\x00\x01\x00\x00\x00\x00\x00\x00\x00", 16u);
    memcpy(acm.secret, "unixnu", 6u);
    acm.secretLen = 6u;

    minimal_sep_set_acm_bridge(&reg, &kMockAcmOps, &acm, 1u);
    assert(minimal_sep_get_acm_link_mode(&reg) == kMinimalSepAcmLinkLinked);

    MinimalSepCapabilities caps;
    assert(minimal_sep_get_capabilities(&reg, &caps) == kMinimalSepStatusSuccess);
    assert((caps.capabilities & kMinimalSepCapAcmBridge) != 0u);

    /* Enroll keybag 3 secret "unixnu" */
    MinimalSepSecretReq req;
    memset(&req, 0, sizeof(req));
    req.handle = kMinimalSepKeybagSession;
    req.secretLen = 6u;
    memcpy(req.secret, "unixnu", 6u);
    assert(minimal_sep_set_secret(&reg, &req, 1000u) == kMinimalSepStatusSuccess);

    /* 1. isAcm=1 with packed 16B ACM handle -> resolves via ACM and verifies */
    uint8_t packedAcm[64];
    memset(packedAcm, 0, sizeof(packedAcm));
    size_t packedAcmLen = build_packed_2slot(packedAcm, acm.handle, 16u, NULL, 0u);
    MinimalSepAcmLinkMode linkMode = kMinimalSepAcmLinkStandalone;
    uint8_t usedFallback = 1u;
    assert(minimal_sep_verify_aks_password(&reg, -3, 3u, 1u, packedAcm, packedAcmLen, 1001u,
                                           &linkMode, &usedFallback) == kMinimalSepStatusSuccess);
    assert(linkMode == kMinimalSepAcmLinkLinked && usedFallback == 0u);
    assert(reg.acmResolveHits == 1u && reg.acmFallbackHits == 0u);

    /* 2. Unknown 16B ACM handle -> Fail-Closed LOCKED with 0 strikes (never hash handle) */
    uint8_t badHandle[16] = {0xff, 0xee};
    size_t badAcmLen = build_packed_2slot(packedAcm, badHandle, 16u, NULL, 0u);
    assert(minimal_sep_verify_aks_password(&reg, -3, 3u, 1u, packedAcm, badAcmLen, 1002u,
                                           &linkMode, &usedFallback) == kMinimalSepStatusLocked);
    MinimalSepKeybagState st;
    assert(minimal_sep_get_keybag_state(&reg, kMinimalSepKeybagSession, 1002u, &st) == kMinimalSepStatusSuccess);
    assert(st.failedCount == 0u);

    /* 3. Plaintext slot0 + 16B acmRef slot1 -> verifies and attaches passphrase back to ACM */
    uint8_t packed2[64];
    memset(packed2, 0, sizeof(packed2));
    size_t packed2Len = build_packed_2slot(packed2, "unixnu", 6u, acm.handle, 16u);
    assert(minimal_sep_verify_aks_password(&reg, -3, 3u, 0u, packed2, packed2Len, 1003u,
                                           &linkMode, &usedFallback) == kMinimalSepStatusSuccess);
    assert(acm.attachCalls == 1u && acm.attachedLen == 6u && memcmp(acm.attached, "unixnu", 6u) == 0);
    assert(reg.acmAttachHits == 1u);

    minimal_sep_registry_destroy(&reg);
    printf("[PASS] test_acm_deep_link_and_attach\n");
}

static void test_acm_auto_degradation_and_standalone(void) {
    MinimalSepRegistry reg;
    uint8_t seed[16] = {2,4,6,8,10,12,14,16,1,3,5,7,9,11,13,15};
    assert(minimal_sep_registry_init(&reg, 3u, minimal_sep_software_backend(), seed) == kMinimalSepStatusSuccess);

    /* 1. ACM bridge registered but not ready (e.g. acm=0..2) -> auto-degrades to "degraded" */
    MockAcmState acm;
    memset(&acm, 0, sizeof(acm));
    acm.ready = 0;
    memcpy(acm.handle, "UNXACM\x01\x00\x02\x00\x00\x00\x00\x00\x00\x00", 16u);
    minimal_sep_set_acm_bridge(&reg, &kMockAcmOps, &acm, 1u);
    assert(minimal_sep_get_acm_link_mode(&reg) == kMinimalSepAcmLinkDegraded);

    MinimalSepCapabilities caps;
    assert(minimal_sep_get_capabilities(&reg, &caps) == kMinimalSepStatusSuccess);
    assert((caps.capabilities & kMinimalSepCapAcmBridge) == 0u);

    /* Unenrolled keybag + aks-sls=3 in degraded mode -> safe fallback succeeds */
    uint8_t packedAcm[64];
    memset(packedAcm, 0, sizeof(packedAcm));
    size_t packedAcmLen = build_packed_2slot(packedAcm, acm.handle, 16u, NULL, 0u);
    MinimalSepAcmLinkMode linkMode = kMinimalSepAcmLinkLinked;
    uint8_t usedFallback = 0u;
    assert(minimal_sep_verify_aks_password(&reg, -3, 3u, 1u, packedAcm, packedAcmLen, 2000u,
                                           &linkMode, &usedFallback) == kMinimalSepStatusSuccess);
    assert(linkMode == kMinimalSepAcmLinkDegraded && usedFallback == 1u);
    assert(reg.acmFallbackHits == 1u);

    /* Enrolled keybag in degraded mode: isAcm=1 MUST fail closed (LOCKED), plaintext still works */
    MinimalSepSecretReq req;
    memset(&req, 0, sizeof(req));
    req.handle = kMinimalSepKeybagSession;
    req.secretLen = 6u;
    memcpy(req.secret, "unixnu", 6u);
    assert(minimal_sep_set_secret(&reg, &req, 2001u) == kMinimalSepStatusSuccess);
    assert(minimal_sep_verify_aks_password(&reg, -3, 3u, 1u, packedAcm, packedAcmLen, 2002u,
                                           &linkMode, &usedFallback) == kMinimalSepStatusLocked);
    assert(minimal_sep_verify_aks_password(&reg, -3, 3u, 0u, (const uint8_t *)"unixnu", 6u, 2003u,
                                           &linkMode, &usedFallback) == kMinimalSepStatusSuccess);

    /* 2. Explicit sep-acm=0 (allowLink=0) forces "standalone" even when ACM is ready */
    acm.ready = 1;
    minimal_sep_set_acm_bridge(&reg, &kMockAcmOps, &acm, 0u);
    assert(minimal_sep_get_acm_link_mode(&reg) == kMinimalSepAcmLinkStandalone);
    assert(minimal_sep_get_capabilities(&reg, &caps) == kMinimalSepStatusSuccess);
    assert((caps.capabilities & kMinimalSepCapAcmBridge) == 0u);
    assert(minimal_sep_verify_aks_password(&reg, -3, 3u, 1u, packedAcm, packedAcmLen, 2004u,
                                           &linkMode, &usedFallback) == kMinimalSepStatusLocked);
    assert(linkMode == kMinimalSepAcmLinkStandalone && usedFallback == 1u);

    minimal_sep_registry_destroy(&reg);
    printf("[PASS] test_acm_auto_degradation_and_standalone\n");
}

static void test_pbkdf2_sha512_od_verifier_and_rotation(void) {
    MinimalSepRegistry reg;
    uint8_t seed[16] = {9,8,7,6,5,4,3,2,1,0,1,2,3,4,5,6};
    assert(minimal_sep_registry_init(&reg, 3u, minimal_sep_software_backend(), seed) == kMinimalSepStatusSuccess);

    static const uint8_t kDk1[64] = {
        0x0du, 0x5fu, 0x1cu, 0x08u, 0x51u, 0xe1u, 0x1cu, 0x8cu, 0x62u, 0xcfu, 0xc5u, 0x14u, 0x92u, 0x13u, 0x39u, 0xd7u,
        0x58u, 0xc9u, 0x44u, 0x81u, 0x36u, 0x47u, 0x2au, 0xecu, 0x8fu, 0x23u, 0x5eu, 0x42u, 0x9bu, 0xc3u, 0xdau, 0xadu,
        0x76u, 0xc7u, 0x09u, 0xa9u, 0x17u, 0xa8u, 0x12u, 0x0fu, 0x2au, 0xe0u, 0x39u, 0x7cu, 0xadu, 0x0eu, 0xe5u, 0x28u,
        0xfcu, 0x66u, 0x8eu, 0x1fu, 0x80u, 0x58u, 0x62u, 0xedu, 0xcbu, 0xd5u, 0x59u, 0x82u, 0x2bu, 0xcau, 0xd5u, 0x73u
    };
    static const uint8_t kDk2[64] = {
        0x90u, 0xe3u, 0x6bu, 0x32u, 0xa5u, 0x7eu, 0xfeu, 0x85u, 0xd1u, 0xc6u, 0x36u, 0x30u, 0x59u, 0xe0u, 0xdeu, 0x99u,
        0x3fu, 0x83u, 0xb4u, 0x74u, 0x87u, 0xefu, 0x91u, 0x85u, 0x40u, 0xcau, 0xa3u, 0x20u, 0x68u, 0xc3u, 0xe8u, 0xbcu,
        0x75u, 0xf0u, 0xfau, 0xedu, 0xc3u, 0x5bu, 0x2eu, 0x13u, 0x15u, 0xcdu, 0xe2u, 0x5bu, 0xb9u, 0xbdu, 0x78u, 0x49u,
        0xabu, 0x28u, 0xf3u, 0x04u, 0x9eu, 0x02u, 0x35u, 0x3du, 0x32u, 0x58u, 0xadu, 0x08u, 0x8fu, 0xc6u, 0x7fu, 0xadu
    };

    MinimalSepPbkdf2VerifierReq vreq;
    memset(&vreq, 0, sizeof(vreq));
    vreq.handle = kMinimalSepKeybagSession;
    vreq.iterations = 2000u;
    vreq.saltLen = 32u;
    vreq.hashLen = 64u;
    for (size_t i = 0; i < 32u; ++i) vreq.salt[i] = (uint8_t)i;
    memcpy(vreq.expectedHash, kDk1, 64u);

    assert(minimal_sep_set_pbkdf2_verifier(&reg, &vreq) == kMinimalSepStatusSuccess);
    /* Idempotent re-sync must succeed cleanly */
    assert(minimal_sep_set_pbkdf2_verifier(&reg, &vreq) == kMinimalSepStatusSuccess);

    MinimalSepSecretReq sreq;
    MinimalSepVerifyResp resp;
    memset(&sreq, 0, sizeof(sreq));
    sreq.handle = kMinimalSepKeybagSession;
    sreq.secretLen = 17u;
    memcpy(sreq.secret, "custom-pass-2026!", 17u);
    assert(minimal_sep_verify_secret(&reg, &sreq, 3000u, &resp) == kMinimalSepStatusSuccess);
    assert(resp.verified == 1u);

    /* Wrong password ("unixnu") MUST be rejected (no hardcoded password!) */
    memset(&sreq, 0, sizeof(sreq));
    sreq.handle = kMinimalSepKeybagSession;
    sreq.secretLen = 6u;
    memcpy(sreq.secret, "unixnu", 6u);
    assert(minimal_sep_verify_secret(&reg, &sreq, 3001u, &resp) == kMinimalSepStatusBadSecret);
    assert(resp.verified == 0u && resp.failedCount == 1u);

    /* Simulate user changing macOS login password -> OpenDirectory sync pushes kDk2 */
    memcpy(vreq.expectedHash, kDk2, 64u);
    assert(minimal_sep_set_pbkdf2_verifier(&reg, &vreq) == kMinimalSepStatusSuccess);

    /* Old password rejected, new password accepted */
    memset(&sreq, 0, sizeof(sreq));
    sreq.handle = kMinimalSepKeybagSession;
    sreq.secretLen = 17u;
    memcpy(sreq.secret, "custom-pass-2026!", 17u);
    assert(minimal_sep_verify_secret(&reg, &sreq, 3002u, &resp) == kMinimalSepStatusBadSecret);

    memset(&sreq, 0, sizeof(sreq));
    sreq.handle = kMinimalSepKeybagSession;
    sreq.secretLen = 16u;
    memcpy(sreq.secret, "rotated-pass-999", 16u);
    assert(minimal_sep_verify_secret(&reg, &sreq, 3003u, &resp) == kMinimalSepStatusSuccess);
    assert(resp.verified == 1u && resp.failedCount == 0u);

    minimal_sep_registry_destroy(&reg);
    printf("[PASS] test_pbkdf2_sha512_od_verifier_and_rotation\n");
}

static void test_aks_16b_16b_acm_magic_dispatch(void) {
    MinimalSepRegistry reg;
    uint8_t seed[16] = {5,4,3,2,1,0,9,8,7,6,5,4,3,2,1,0};
    assert(minimal_sep_registry_init(&reg, 3u, minimal_sep_software_backend(), seed) == kMinimalSepStatusSuccess);

    MockAcmState acm;
    memset(&acm, 0, sizeof(acm));
    acm.ready = 1;
    memcpy(acm.handle, "UKEACM\x01\x00\x09\x00\x00\x00\x00\x00\x00\x00", 16u);
    memcpy(acm.secret, "my-real-pw", 10u);
    acm.secretLen = 10u;
    minimal_sep_set_acm_bridge(&reg, &kMockAcmOps, &acm, 1u);

    MinimalSepSecretReq req;
    memset(&req, 0, sizeof(req));
    req.handle = kMinimalSepKeybagSession;
    req.secretLen = 10u;
    memcpy(req.secret, "my-real-pw", 10u);
    assert(minimal_sep_set_secret(&reg, &req, 4000u) == kMinimalSepStatusSuccess);

    /* Case 1: cnt=2, s0=16B non-ACM (e.g. UUID), s1=16B UKEACM handle -> resolves from ACM(s1) */
    uint8_t fakeUuid[16] = {0xc7,0x19,0x62,0xe7,0x54,0x8b,0x43,0x4b,0x81,0x8c,0xd0,0x40,0x71,0x3e,0xc1,0xf0};
    uint8_t packed[64];
    size_t packedLen = build_packed_2slot(packed, fakeUuid, 16u, acm.handle, 16u);
    assert(packedLen == 44u);
    MinimalSepAcmLinkMode linkMode = kMinimalSepAcmLinkStandalone;
    uint8_t usedFallback = 0u;
    assert(minimal_sep_verify_aks_password(&reg, -3, 3u, 1u, packed, packedLen, 4001u,
                                           &linkMode, &usedFallback) == kMinimalSepStatusSuccess);
    assert(reg.acmResolveHits == 1u);

    /* Case 2: cnt=2, s0=16B UKEACM handle, s1=16B UKEACM handle -> resolves from ACM(s0) */
    packedLen = build_packed_2slot(packed, acm.handle, 16u, acm.handle, 16u);
    assert(packedLen == 44u);
    assert(minimal_sep_verify_aks_password(&reg, -3, 3u, 1u, packed, packedLen, 4002u,
                                           &linkMode, &usedFallback) == kMinimalSepStatusSuccess);
    assert(reg.acmResolveHits == 2u);

    /* Case 3: ACM holds wrong password -> Fail-Closed BadSecret */
    memcpy(acm.secret, "wrong-pw!!", 10u);
    assert(minimal_sep_verify_aks_password(&reg, -3, 3u, 1u, packed, packedLen, 4003u,
                                           &linkMode, &usedFallback) == kMinimalSepStatusBadSecret);

    minimal_sep_registry_destroy(&reg);
    printf("[PASS] test_aks_16b_16b_acm_magic_dispatch\n");
}

int main(void) {
    test_qtee_and_platform_fail_closed_without_hooks();
    test_audit_only_mode_fail_closed();
    test_keybag3_lockout_rotation_and_expiry();
    test_nonce_bound_blob_seal_unseal();
    test_audit_selector_dedup();
    test_acm_deep_link_and_attach();
    test_acm_auto_degradation_and_standalone();
    test_pbkdf2_sha512_od_verifier_and_rotation();
    test_aks_16b_16b_acm_magic_dispatch();
    printf("ALL MinimalAppleSEP 0.2.0-hardened host tests PASSED!\n");
    return 0;
}
