/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * MinimalAppleACMAbi.h — User-kernel ABI definitions for MinimalAppleACM.
 *
 * Grounded in macOS 27.3 (26C5035r) AppleCredentialManagerUserClient::sMethods
 * (0xfffffe000800a998) and _validateCommand (0xfffffe00090460b8).
 *
 * Pure C header with zero XNU dependencies so host unit tests and the kernel
 * driver share identical layout checks.
 */
#pragma once

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/*
 * External method selectors observed in 26C5035r
 * AppleCredentialManagerUserClient::sMethods (3 entries):
 *   0: extPerformCommand   (0 scalar in, variable struct in, 0 scalar out, variable struct out)
 *   1: extDoubleClick      (0 scalar in, 0 struct in,        1 scalar out, 0 struct out)
 *   2: extGetLoggingLevel  (0 scalar in, 0 struct in,        1 scalar out, 0 struct out)
 */
enum {
    kMinimalACMSelectorPerformCommand  = 0,
    kMinimalACMSelectorDoubleClick     = 1,
    kMinimalACMSelectorGetLoggingLevel = 2,
    kMinimalACMSelectorCount           = 3
};

/* Minimum command buffer size enforced by _validateCommand (cmp x0, #7; b.ls). */
#define MINIMAL_ACM_MIN_COMMAND_SIZE 8u
#define MINIMAL_ACM_MAX_COMMAND_SIZE 16384u

/* Audit flags indicating whether IOKit passed out-of-line IOMemoryDescriptors. */
enum {
    kMinimalACMFlagInDescriptor  = 1u << 0,
    kMinimalACMFlagOutDescriptor = 1u << 1
};

/*
 * Verified command opcodes from 26C5035r LibCall_* & bt237 live MinimalACMAudit.
 * Wire responses are raw payloads (no 8-byte status prefix); errors are returned
 * via IOKit IOReturn.
 */
enum {
    kMinimalACMCmdContextCreateLegacy  = 0x01u, /* out=17: 16B handle + 1B flag */
    kMinimalACMCmdContextDelete        = 0x02u, /* in=24 (8B hdr + 16B handle), out=0 */
    kMinimalACMCmdVerifyPolicy         = 0x03u, /* in>=24 (8B hdr + 16B handle + policy), out=20 */
    kMinimalACMCmdContainsCredType     = 0x04u, /* in=32 (8B hdr + 16B handle + 4B type + 4B purpose), out=4 */
    kMinimalACMCmdRemoveCredByType     = 0x09u, /* in=32 (8B hdr + 16B handle + 4B type + 4B scope), out=0 */
    kMinimalACMCmdContextCreateExtLeg  = 0x12u, /* in=24 (8B hdr + 16B handle), out=5 */
    kMinimalACMCmdContextActivate      = 0x13u, /* in=24 (8B hdr + 16B handle), out=0 */
    kMinimalACMCmdFeatureProbe         = 0x16u, /* in=9, out=1 */
    kMinimalACMCmdGetEnvVar            = 0x19u, /* in=12, out=128 */
    kMinimalACMCmdKernelControl        = 0x1au, /* in=16|17, out=8192 (outDesc) */
    kMinimalACMCmdContextCreate        = 0x24u, /* in=8, out=21: 16B handle + 1B flag + 4B info */
    kMinimalACMCmdContextCreateExtForm = 0x25u, /* in=24 (8B hdr + 16B handle), out=9 */
    kMinimalACMCmdContextSetData       = 0x28u, /* in>=32 (8B hdr + 16B handle + 4B type + 4B len + data), out=0 */
    kMinimalACMCmdContextGetData       = 0x29u, /* in>=29 (8B hdr + 16B handle + 4B (prop<<16|type) + 1B flag), out=N */
    kMinimalACMCmdSetEnvVar            = 0x2cu, /* in=52, out=0 */
    kMinimalACMCmdContextCreateFlags   = 0x34u  /* in=8, out=21: 16B handle + 1B flag + 4B info */
};

#define MINIMAL_ACM_HANDLE_SIZE           16u
#define MINIMAL_ACM_CREATE_LEGACY_OUTSIZE 17u
#define MINIMAL_ACM_CREATE_OUTSIZE        21u
#define MINIMAL_ACM_CREATE_EXT_LEG_OUT    5u  /* 4B valid=1 + 1B flag */
#define MINIMAL_ACM_CREATE_EXT_OUTSIZE    9u  /* 4B valid=1 + 1B flag + 4B info */
#define MINIMAL_ACM_VERIFY_POLICY_OUTSIZE 20u /* 4B satisfied=0 + 16B leaf requirement */
#define MINIMAL_ACM_CRED_QUERY_INSIZE     32u /* 8B cmd + 16B handle + 4B credType + 4B purpose/scope */
#define MINIMAL_ACM_CRED_QUERY_OUTSIZE    4u  /* 4B uint32_t present (0 or 1) */
#define MINIMAL_ACM_SET_DATA_HDR_SIZE     32u /* 8B cmd + 16B handle + 4B type + 4B len */
#define MINIMAL_ACM_GET_DATA_MIN_SIZE     29u /* 8B cmd + 16B handle + 4B type + 1B flag */
#define MINIMAL_ACM_ENV_HDR_SIZE          12u /* 8B cmd + 4B varId */
#define MINIMAL_ACM_ENV_VAR_POOL_INFO     69u /* 0x45: 26-byte context pool info */
#define MINIMAL_ACM_POOL_INFO_OUTSIZE     26u /* 2B maxTotal + 2B maxDisp + 11*2B counts */

/* Standard ACM return codes observed in coreauthd / LocalAuthentication logs. */
enum {
    kMinimalACMStatusSuccess        = 0,
    kMinimalACMStatusInvalidParam   = -1,
    kMinimalACMStatusNoMemory       = -2,
    kMinimalACMStatusNotFound       = -3,
    kMinimalACMStatusAccessDenied   = -4,
    kMinimalACMStatusNotSupported   = -5, /* matches ACMContextCreateWithFlags rc=-5 */
    kMinimalACMStatusBusy           = -6
};

/*
 * 8-byte common command header validated by AppleCredentialManagerUserClient::_validateCommand.
 * Offset +4 (command) is inspected via `ldrb w8, [x0, #4]` before dispatching.
 */
typedef struct __attribute__((packed)) MinimalACMCommandHeader {
    uint32_t version;    /* offset 0: protocol / struct version or flags */
    uint8_t  command;    /* offset 4: command opcode byte */
    uint8_t  reserved[3];/* offset 5..7: padding / sub-flags */
} MinimalACMCommandHeader;

/*
 * Minimal 8-byte response header returned to user space when auditing or
 * answering basic skeleton commands.
 */
typedef struct __attribute__((packed)) MinimalACMResponseHeader {
    int32_t  status;     /* offset 0: ACM status code (0 = success, < 0 = error) */
    uint32_t payloadLen; /* offset 4: bytes following this header */
} MinimalACMResponseHeader;

#if defined(__STDC_VERSION__) && __STDC_VERSION__ >= 201112L
_Static_assert(sizeof(MinimalACMCommandHeader) == MINIMAL_ACM_MIN_COMMAND_SIZE,
               "MinimalACMCommandHeader must be 8 bytes");
_Static_assert(offsetof(MinimalACMCommandHeader, command) == 4,
               "command opcode must sit at offset +4");
_Static_assert(sizeof(MinimalACMResponseHeader) == 8,
               "MinimalACMResponseHeader must be 8 bytes");
#elif defined(__cplusplus) && __cplusplus >= 201103L
static_assert(sizeof(MinimalACMCommandHeader) == MINIMAL_ACM_MIN_COMMAND_SIZE,
              "MinimalACMCommandHeader must be 8 bytes");
static_assert(offsetof(MinimalACMCommandHeader, command) == 4,
              "command opcode must sit at offset +4");
static_assert(sizeof(MinimalACMResponseHeader) == 8,
              "MinimalACMResponseHeader must be 8 bytes");
#endif

#ifdef __cplusplus
}
#endif
