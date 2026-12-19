/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * MinimalAppleSEPAbi.h — Pure-C ABI definitions for MinimalAppleSEP (0.2.0-hardened).
 *
 * Zero XNU dependencies so host unit tests and kernel driver share identical
 * layout, selector, and error-code contracts.
 */
#pragma once

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Keybag handle constants observed in MobileKeyBag / LocalAuthentication. */
enum {
    kMinimalSepKeybagSystem      = 0,  /* system device keybag */
    kMinimalSepKeybagBackup      = 1,
    kMinimalSepKeybagEscrow      = 2,
    kMinimalSepKeybagSession     = 3   /* keybag 3: macOS user/iCloud local-secret bag */
};

/*
 * External method selectors for MinimalAppleSEPUserClient (root-only mutators).
 */
enum {
    kMinimalSepSelGetCapabilities = 0, /* out: MinimalSepCapabilities */
    kMinimalSepSelGetKeybagState  = 1, /* in: handle, out: MinimalSepKeybagState */
    kMinimalSepSelSetSecret       = 2, /* in: MinimalSepSecretReq, out: none */
    kMinimalSepSelVerifySecret    = 3, /* in: MinimalSepSecretReq, out: MinimalSepVerifyResp */
    kMinimalSepSelLockKeybag        = 4, /* in: handle, out: none */
    kMinimalSepSelSealBlob          = 5, /* in: MinimalSepBlobReq, out: sealed blob */
    kMinimalSepSelUnsealBlob        = 6, /* in: MinimalSepBlobReq, out: plaintext */
    kMinimalSepSelSetPbkdf2Verifier = 7, /* in: MinimalSepPbkdf2VerifierReq (root-only), out: none */
    kMinimalSepSelCount             = 8
};

/* Return codes aligned with IOKit IOReturn / AppleKeyStore / MobileKeyBag. */
enum {
    kMinimalSepStatusSuccess      = 0,
    kMinimalSepStatusInvalidParam = -536870206, /* kIOReturnBadArgument   (0xe00002c2) */
    kMinimalSepStatusUnsupported  = -536870201, /* kIOReturnUnsupported   (0xe00002c7) */
    kMinimalSepStatusNotPriv      = -536870207, /* kIOReturnNotPrivileged (0xe00002c1) */
    kMinimalSepStatusBadSecret    = -536870194, /* kIOReturnNotReadable   (0xe00002ce -> MKB -3) */
    kMinimalSepStatusLocked       = -536870174, /* kIOReturnNotPermitted  (0xe00002e2) */
    kMinimalSepStatusNotFound     = -536870160, /* kIOReturnNotFound      (0xe00002f0) */
    kMinimalSepStatusNoMemory     = -536870211  /* kIOReturnNoMemory      (0xe00002bd) */
};

/* Honest backend capability bitmask (never claim unimplemented hardware). */
enum {
    kMinimalSepCapSoftwareVault = 1u << 0,
    kMinimalSepCapPlatformBound = 1u << 1, /* bound to immutable platform identity (UUID/chip-id) */
    kMinimalSepCapQteeTransport = 1u << 2, /* real QTEE SMC TA key derivation wired */
    kMinimalSepCapUfsRpmb       = 1u << 3, /* real UFS RPMB authenticated persistence wired */
    kMinimalSepCapAcmBridge     = 1u << 4, /* in-kernel MinimalAppleACM / AppleKeyStore bridge */
    kMinimalSepCapNonceSealing  = 1u << 5  /* randomized nonce + handle-bound AEAD sealing */
};

#define MINIMAL_SEP_ABI_VERSION       2u
#define MINIMAL_SEP_MAX_SECRET_LEN    128u
#define MINIMAL_SEP_ROOT_KEY_LEN      32u
#define MINIMAL_SEP_SALT_LEN          16u
#define MINIMAL_SEP_NONCE_LEN         16u
#define MINIMAL_SEP_TAG_LEN           32u
#define MINIMAL_SEP_BLOB_HDR_V2_SIZE  60u /* 4 magic + 4 handle + 4 len + 16 nonce + 32 tag */
#define MINIMAL_SEP_MAX_BLOB_LEN      4096u
#define MINIMAL_SEP_MAX_FAIL_STREAK   5u
#define MINIMAL_SEP_LOCKOUT_SECONDS   60u
#define MINIMAL_SEP_PBKDF2_SALT_LEN   32u
#define MINIMAL_SEP_PBKDF2_HASH_LEN   64u
#define MINIMAL_SEP_PBKDF2_MIN_ITER   1000u
#define MINIMAL_SEP_PBKDF2_MAX_ITER   500000u

typedef struct {
    int32_t  handle;
    uint32_t iterations;
    uint32_t saltLen;
    uint32_t hashLen;
    uint8_t  salt[MINIMAL_SEP_PBKDF2_SALT_LEN];
    uint8_t  expectedHash[MINIMAL_SEP_PBKDF2_HASH_LEN];
} MinimalSepPbkdf2VerifierReq;

typedef struct {
    uint32_t abiVersion;
    uint32_t mode;
    uint32_t backendKind;
    uint32_t capabilities;
} MinimalSepCapabilities;

typedef struct {
    int32_t  handle;
    uint32_t configured;   /* 1 if a local secret is enrolled for this keybag */
    uint32_t unlocked;     /* 1 if currently unlocked */
    uint32_t failedCount;  /* consecutive verification failures */
    uint32_t backoffSec;   /* remaining lockout backoff seconds (0 if not blocked) */
} MinimalSepKeybagState;

typedef struct {
    int32_t  handle;
    uint32_t secretLen;
    uint8_t  secret[MINIMAL_SEP_MAX_SECRET_LEN];
    uint32_t newSecretLen; /* used when rotating an existing secret */
    uint8_t  newSecret[MINIMAL_SEP_MAX_SECRET_LEN];
} MinimalSepSecretReq;

typedef struct {
    uint32_t verified;     /* 1 = verified, 0 = rejected */
    uint32_t failedCount;
    uint32_t backoffSec;
    uint32_t reserved;
} MinimalSepVerifyResp;

typedef struct {
    int32_t  handle;       /* keybag handle bound into AEAD tag & keystream */
    uint32_t dataLen;
    uint8_t  data[MINIMAL_SEP_MAX_BLOB_LEN + MINIMAL_SEP_BLOB_HDR_V2_SIZE];
} MinimalSepBlobReq;

#ifdef __cplusplus
}
#endif
