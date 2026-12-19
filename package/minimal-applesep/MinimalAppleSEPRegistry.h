/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * MinimalAppleSEPRegistry.h — Pure-C state machine, audit ring, nonce-bound
 * AEAD blob sealing, and AppleKeyStore / MinimalAppleACM in-kernel bridge.
 */
#pragma once

#include <stddef.h>
#include <stdint.h>

#include "MinimalAppleSEPAbi.h"
#include "MinimalAppleSEPBackend.h"

#ifdef __cplusplus
extern "C" {
#endif

#define MINIMAL_SEP_MAX_KEYBAGS   4u
#define MINIMAL_SEP_AUDIT_SLOTS   32u

typedef struct {
    uint32_t selector;
    uint32_t lastInSize;
    uint32_t lastOutSize;
    int32_t  lastStatus;
    uint32_t hits;
} MinimalSepAuditEntry;

enum {
    kMinimalSepVerifierNone        = 0,
    kMinimalSepVerifierHmacSha256  = 1,
    kMinimalSepVerifierPbkdf2Sha512 = 2
};

typedef struct {
    int32_t  handle;
    uint8_t  configured;
    uint8_t  unlocked;
    uint8_t  verifierKind;
    uint8_t  reserved;
    uint32_t failedCount;
    uint64_t lockoutUntilSec; /* monotonic uptime seconds until lockout expires */
    uint8_t  salt[MINIMAL_SEP_SALT_LEN];
    uint8_t  verifier[MINIMAL_SEP_TAG_LEN]; /* keyed digest of local secret (HMAC-SHA256) */
    uint32_t pbkdf2Iterations;
    uint32_t pbkdf2SaltLen;
    uint32_t pbkdf2HashLen;
    uint8_t  pbkdf2Salt[MINIMAL_SEP_PBKDF2_SALT_LEN];
    uint8_t  pbkdf2Hash[MINIMAL_SEP_PBKDF2_HASH_LEN];
} MinimalSepKeybagSlot;

typedef struct {
    int32_t  handle;
    uint8_t  verifierKind;
    uint8_t  salt[MINIMAL_SEP_SALT_LEN];
    uint8_t  verifier[MINIMAL_SEP_TAG_LEN];
    uint8_t  rootKey[MINIMAL_SEP_ROOT_KEY_LEN];
    uint32_t pbkdf2Iterations;
    uint32_t pbkdf2SaltLen;
    uint32_t pbkdf2HashLen;
    uint8_t  pbkdf2Salt[MINIMAL_SEP_PBKDF2_SALT_LEN];
    uint8_t  pbkdf2Hash[MINIMAL_SEP_PBKDF2_HASH_LEN];
} MinimalSepVerifierSnapshot;

typedef struct {
    uint32_t                    mode;
    const MinimalSepBackendOps *backend;
    void                       *backendCtx;
    uint8_t                     rootKeyReady;
    uint8_t                     rootKey[MINIMAL_SEP_ROOT_KEY_LEN];
    uint64_t                    nonceCounter; /* monotonic counter mixed into seal nonces */
    MinimalSepKeybagSlot        keybags[MINIMAL_SEP_MAX_KEYBAGS];
    MinimalSepAuditEntry        audit[MINIMAL_SEP_AUDIT_SLOTS];
    uint32_t                    auditCount;
    uint64_t                    totalCalls;
    uint64_t                    verifyAttempts;
    uint64_t                    verifyFailures;
    const MinimalSepAcmBridgeOps *acmBridge;
    void                       *acmBridgeCtx;
    uint32_t                    acmLinkPolicy;   /* 1=auto-link (default), 0=force standalone */
    uint64_t                    acmResolveHits;  /* successful ACM handle -> passphrase unwraps */
    uint64_t                    acmAttachHits;   /* successful verified passphrase -> ACM attaches */
    uint64_t                    acmFallbackHits; /* auto-degraded/standalone isAcm fallbacks */
} MinimalSepRegistry;

/* Lifecycle */
int32_t minimal_sep_registry_init(MinimalSepRegistry *reg,
                                  uint32_t mode,
                                  const MinimalSepBackendOps *backend,
                                  void *backendCtx);
void    minimal_sep_registry_destroy(MinimalSepRegistry *reg);

/* Audit helper (deduplicated strictly by selector so size variants never evict selectors) */
void minimal_sep_audit_record(MinimalSepRegistry *reg,
                              uint32_t selector,
                              size_t inSize,
                              size_t outSize,
                              int32_t status);
size_t minimal_sep_format_audit(const MinimalSepRegistry *reg,
                                char *buf,
                                size_t bufSize);

/* Keybag operations (Fail-Closed, real monotonic-second lockout enforcement) */
int32_t minimal_sep_get_capabilities(const MinimalSepRegistry *reg,
                                     MinimalSepCapabilities *outCaps);
int32_t minimal_sep_get_keybag_state(const MinimalSepRegistry *reg,
                                     int32_t handle,
                                     uint64_t nowSec,
                                     MinimalSepKeybagState *outState);
int32_t minimal_sep_set_secret(MinimalSepRegistry *reg,
                               const MinimalSepSecretReq *req,
                               uint64_t nowSec);
int32_t minimal_sep_set_pbkdf2_verifier(MinimalSepRegistry *reg,
                                        const MinimalSepPbkdf2VerifierReq *req);
int32_t minimal_sep_verify_secret(MinimalSepRegistry *reg,
                                  const MinimalSepSecretReq *req,
                                  uint64_t nowSec,
                                  MinimalSepVerifyResp *outResp);
/* Lock-splitting helpers so expensive PBKDF2 runs strictly outside SEP fLock. */
int32_t minimal_sep_snapshot_verifier(MinimalSepRegistry *reg,
                                      int32_t handle,
                                      uint64_t nowSec,
                                      MinimalSepVerifierSnapshot *outSnap,
                                      MinimalSepVerifyResp *outLockedResp);
int     minimal_sep_eval_verifier(const MinimalSepVerifierSnapshot *snap,
                                  const uint8_t *secret,
                                  size_t secretLen);
void    minimal_sep_wipe_verifier_snapshot(MinimalSepVerifierSnapshot *snap);
int32_t minimal_sep_finish_verify(MinimalSepRegistry *reg,
                                  int32_t handle,
                                  uint64_t nowSec,
                                  int matched,
                                  MinimalSepVerifyResp *outResp);
int32_t minimal_sep_lock_keybag(MinimalSepRegistry *reg, int32_t handle);

/*
 * Nonce-randomized, handle-bound authenticated blob sealing (format v2 "MSE2").
 * If `entropy16` is NULL, derives a unique per-call nonce from (rootKey, handle,
 * ++nonceCounter); in kernel callers should pass 16 random bytes from read_random().
 */
int32_t minimal_sep_seal_blob(MinimalSepRegistry *reg,
                              int32_t handle,
                              const uint8_t *entropy16,
                              const uint8_t *plain,
                              size_t plainLen,
                              uint8_t *outBlob,
                              size_t outCap,
                              size_t *outLen);
int32_t minimal_sep_unseal_blob(const MinimalSepRegistry *reg,
                                int32_t handle,
                                const uint8_t *blob,
                                size_t blobLen,
                                uint8_t *outPlain,
                                size_t outCap,
                                size_t *outLen);

/*
 * Runtime ACM companion bridge & automatic degradation controls.
 * Callers in kernel MUST invoke ACM bridge callbacks strictly outside SEP fLock
 * (preserving acyclic lock order: AKS -> ACM -> SEP) using the 3-phase helpers.
 */
void                  minimal_sep_set_acm_bridge(MinimalSepRegistry *reg,
                                                 const MinimalSepAcmBridgeOps *ops,
                                                 void *ctx,
                                                 uint32_t allowLink);
MinimalSepAcmLinkMode minimal_sep_get_acm_link_mode(const MinimalSepRegistry *reg);
const char           *minimal_sep_acm_link_name(MinimalSepAcmLinkMode mode);

/*
 * Parse libaks kAKSVerifyPassword packed buffer:
 *   [u32 count][u32 slot0Len][slot0 bytes padded to 4B]
 *   [optional: u32 slot1Len][slot1 bytes (16B acmRef)]
 * Returns 1 if valid packed layout, 0 otherwise.
 */
int minimal_sep_parse_aks_verify_packed(const uint8_t *buf,
                                        size_t size,
                                        size_t *passOffOut,
                                        size_t *passLenOut,
                                        size_t *acmOffOut,
                                        size_t *acmLenOut);

typedef struct {
    uint8_t               secret[MINIMAL_SEP_MAX_SECRET_LEN];
    size_t                secretLen;
    uint8_t               attachHandle[16];
    uint8_t               hasAttachHandle;
    uint8_t               isAcm;
    uint8_t               acmResolved;
    uint8_t               usedFallback;
    MinimalSepAcmLinkMode linkMode;
} MinimalSepAksPrepared;

/* Phase 1 (NO SEP lock held): parse buffer & unwrap 16B ACM handle if linked. */
int32_t minimal_sep_prepare_aks_secret(const MinimalSepAcmBridgeOps *acmOps,
                                       void *acmCtx,
                                       uint32_t allowLink,
                                       uint32_t isAcm,
                                       const uint8_t *rawIn,
                                       size_t rawLen,
                                       MinimalSepAksPrepared *outPrep);

/* Phase 2 (SEP lock held): verify against enrolled keybag or passwordless fallback. */
int32_t minimal_sep_commit_aks_verify(MinimalSepRegistry *reg,
                                      int32_t handle,
                                      uint32_t aksLockState,
                                      const MinimalSepAksPrepared *prep,
                                      uint64_t nowSec,
                                      uint8_t *outShouldAttach);

/* Phase 3 (NO SEP lock held): attach verified passphrase back to ACM context. */
int32_t minimal_sep_finish_aks_attach(const MinimalSepAcmBridgeOps *acmOps,
                                      void *acmCtx,
                                      const MinimalSepAksPrepared *prep);

/* Wipe sensitive stack copy of MinimalSepAksPrepared. */
void    minimal_sep_wipe_aks_prepared(MinimalSepAksPrepared *prep);

/* Single-threaded convenience wrapper (for host tests). */
int32_t minimal_sep_verify_aks_password(MinimalSepRegistry *reg,
                                        int32_t handle,
                                        uint32_t aksLockState,
                                        uint32_t isAcm,
                                        const uint8_t *rawIn,
                                        size_t rawLen,
                                        uint64_t nowSec,
                                        MinimalSepAcmLinkMode *outLinkMode,
                                        uint8_t *outUsedFallback);

/*
 * In-kernel bridge for UniXNU's existing `AppleKeyStore` (NativeKeyStoreEvents.cpp)
 * and `MinimalAppleACM` (optional runtime linkage with automatic degradation).
 */
void    minimal_sep_register_acm_bridge_kernel(const MinimalSepAcmBridgeOps *ops, void *ctx);
int32_t minimal_sep_verify_aks_password_kernel(int32_t handle,
                                               uint32_t aksLockState,
                                               uint32_t isAcm,
                                               const uint8_t *rawIn,
                                               size_t rawLen);
int32_t minimal_sep_verify_passcode_kernel(int32_t handle,
                                           const uint8_t *secret,
                                           size_t secretLen);
int32_t minimal_sep_query_keybag_state_kernel(int32_t handle,
                                              MinimalSepKeybagState *outState);
/* Forward unsupported AppleKeyStore selectors from KeyStoreProbe into MinimalSEPAudit (0x1000 + sel). */
void    minimal_sep_aks_audit_kernel(uint32_t aksSelector, int32_t aksRc);

#ifdef __cplusplus
}
#endif
