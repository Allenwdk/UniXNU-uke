/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * MinimalAppleSEPBackend.h — Pluggable root-key / sealing backend interface.
 *
 * Strict honesty & Fail-Closed guarantees:
 *   - kMinimalSepBackendSoftware   : ephemeral software root for host tests &
 *     bring-up (never claims hardware/QTEE/RPMB capabilities).
 *   - kMinimalSepBackendPlatformId : deterministic board-identity root (e.g.
 *     IOPlatformUUID + unique-chip-id + read-only UFS descriptor); fails closed
 *     if required identity inputs are absent (no silent partial-input fallback).
 *   - kMinimalSepBackendQteeRpmb   : real Qualcomm QTEE SMC TA + UFS RPMB root;
 *     fails closed with kMinimalSepStatusUnsupported until a board wires
 *     `minimal_sep_board_qtee_derive_key()`.
 *
 * Security boundary (explicit):
 *   Even with QTEE/RPMB wired, this protects *local* device secrets (passcode
 *   verifier, local keybag 3, ACM/AKS bridge, local vault). It does NOT hold
 *   Apple factory SEP fused UID/GID keys or BAA certs (FairPlay / iCloud ADP
 *   remain outside hardware emulation scope).
 */
#pragma once

#include <stddef.h>
#include <stdint.h>

#include "MinimalAppleSEPAbi.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    kMinimalSepBackendNone       = 0,
    kMinimalSepBackendSoftware   = 1,
    kMinimalSepBackendPlatformId = 2,
    kMinimalSepBackendQteeRpmb   = 3
} MinimalSepBackendKind;

typedef struct MinimalSepBackendOps {
    MinimalSepBackendKind kind;
    const char *name;
    uint32_t capabilities;

    /* Initialize backend and derive 32-byte device root key. */
    int32_t (*initRootKey)(void *ctx, uint8_t rootKeyOut[MINIMAL_SEP_ROOT_KEY_LEN]);

    /* Optional persistent slot read/write (e.g. UFS RPMB or NVRAM/file slot). */
    int32_t (*readSlot)(void *ctx, uint32_t slotId, void *buf, size_t maxLen, size_t *outLen);
    int32_t (*writeSlot)(void *ctx, uint32_t slotId, const void *buf, size_t len);
} MinimalSepBackendOps;

/* Built-in software backend for host tests and bring-up (no hardware deps). */
const MinimalSepBackendOps *minimal_sep_software_backend(void);

/*
 * Platform-identity backend (honest capabilities: PlatformBound, NO QTEE/RPMB claim).
 * Probes weak board hook `minimal_sep_board_platform_derive_key()`.
 */
const MinimalSepBackendOps *minimal_sep_platform_backend(void);

/*
 * True QTEE + UFS RPMB backend scaffold.
 * Probes weak board hook `minimal_sep_board_qtee_derive_key()` and fails closed
 * with kMinimalSepStatusUnsupported until real QTEE TA key derivation is wired.
 */
const MinimalSepBackendOps *minimal_sep_qtee_backend(void);

/*
 * Weak board-level hooks (optional):
 *   - minimal_sep_board_platform_derive_key : immutable board identity KDF
 *   - minimal_sep_board_qtee_derive_key     : real QTEE SMC TA + RPMB KDF
 */
int32_t minimal_sep_board_platform_derive_key(uint8_t keyOut[MINIMAL_SEP_ROOT_KEY_LEN])
    __attribute__((weak));
int32_t minimal_sep_board_qtee_derive_key(uint8_t keyOut[MINIMAL_SEP_ROOT_KEY_LEN])
    __attribute__((weak));
const char *minimal_sep_board_qtee_diag(void)
    __attribute__((weak));

/*
 * Optional runtime bridge to MinimalAppleACM (deep link with automatic fallback).
 * Registered dynamically at runtime so MinimalAppleSEP has zero compile/link-time
 * dependency on MinimalAppleACM (safe on static arm64e kernels without weak_import).
 */
typedef enum {
    kMinimalSepAcmLinkStandalone = 0, /* no ACM bridge registered or disabled via sep-acm=0 */
    kMinimalSepAcmLinkLinked     = 1, /* ACM bridge registered and ready (acm=3) */
    kMinimalSepAcmLinkDegraded   = 2  /* ACM bridge registered but not ready; auto-degraded */
} MinimalSepAcmLinkMode;

typedef struct MinimalSepAcmBridgeOps {
    int32_t (*isReady)(void *ctx);
    int32_t (*copyPassphrase)(void *ctx,
                              const uint8_t handle[16],
                              uint8_t *outPass,
                              size_t outCap,
                              size_t *outLen);
    int32_t (*attachVerifiedPassphrase)(void *ctx,
                                        const uint8_t handle[16],
                                        const uint8_t *pass,
                                        size_t passLen);
} MinimalSepAcmBridgeOps;

#ifdef __cplusplus
}
#endif
