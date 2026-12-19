/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * MinimalAppleACMRegistry.c — Pure C command auditor & context table skeleton
 * for MinimalAppleACM (zero XNU dependencies).
 */
#include "MinimalAppleACMRegistry.h"

#include <string.h>

void minimal_acm_registry_init(MinimalACMRegistry *reg) {
    if (!reg) return;
    memset(reg, 0, sizeof(*reg));
    reg->loggingLevel = 0;
    reg->doubleClickCount = 0;
    reg->nextHandleId = 1;
}

static uint32_t record_audit(MinimalACMRegistry *reg,
                             uint8_t command,
                             uint32_t version,
                             uint32_t inSize,
                             uint32_t outSize,
                             uint32_t ioFlags,
                             const uint8_t *inBytes,
                             bool *isNewEntry) {
    if (isNewEntry) *isNewEntry = false;
    reg->auditTotalCount++;

    for (uint32_t i = 0; i < MINIMAL_ACM_MAX_AUDIT_ENTRIES; ++i) {
        if (reg->audit[i].used &&
            reg->audit[i].command == command &&
            reg->audit[i].version == version &&
            reg->audit[i].lastInSize == inSize &&
            reg->audit[i].lastOutSize == outSize) {
            reg->audit[i].lastFlags = ioFlags;
            reg->audit[i].hitCount++;
            return reg->audit[i].hitCount;
        }
    }

    for (uint32_t i = 0; i < MINIMAL_ACM_MAX_AUDIT_ENTRIES; ++i) {
        if (!reg->audit[i].used) {
            reg->audit[i].used = true;
            reg->audit[i].command = command;
            reg->audit[i].version = version;
            reg->audit[i].lastInSize = inSize;
            reg->audit[i].lastOutSize = outSize;
            reg->audit[i].lastFlags = ioFlags;
            reg->audit[i].hitCount = 1;
            uint8_t cap = inSize < MINIMAL_ACM_AUDIT_HEX_BYTES
                              ? (uint8_t)inSize
                              : (uint8_t)MINIMAL_ACM_AUDIT_HEX_BYTES;
            if (inBytes && cap > 0) {
                memcpy(reg->audit[i].firstHex, inBytes, cap);
                reg->audit[i].firstHexLen = cap;
            } else {
                reg->audit[i].firstHexLen = 0;
            }
            reg->auditUniqueCount++;
            if (isNewEntry) *isNewEntry = true;
            return 1;
        }
    }

    return reg->auditTotalCount;
}

static MinimalACMContextSlot *find_context_by_bytes(MinimalACMRegistry *reg,
                                                   const uint8_t handle[MINIMAL_ACM_HANDLE_SIZE]) {
    if (!reg || !handle) return NULL;
    for (uint32_t i = 0; i < MINIMAL_ACM_MAX_CONTEXTS; ++i) {
        if (reg->contexts[i].inUse &&
            memcmp(reg->contexts[i].handleBytes, handle, MINIMAL_ACM_HANDLE_SIZE) == 0) {
            return &reg->contexts[i];
        }
    }
    return NULL;
}

static int acm_str_contains(const char *hay, size_t hayLen, const char *needle) {
    size_t nLen = 0u;
    while (needle[nLen] != '\0') ++nLen;
    if (nLen == 0u || nLen > hayLen) return 0;
    for (size_t i = 0u; i + nLen <= hayLen; ++i) {
        size_t j = 0u;
        while (j < nLen && hay[i + j] == needle[j]) ++j;
        if (j == nLen) return 1;
    }
    return 0;
}

/*
 * Check whether a verified passcode credential in this ACM context may satisfy
 * the requested VerifyPolicy (cmd=0x03) policy string.
 * Biometrics-only, Watch, or Companion policies stay strictly Fail-Closed.
 */
static int acm_policy_allows_passcode_reuse(const uint8_t *inBuf, size_t inSize) {
    const size_t policyOff = MINIMAL_ACM_MIN_COMMAND_SIZE + MINIMAL_ACM_HANDLE_SIZE;
    if (!inBuf || inSize <= policyOff) {
        return 1;
    }
    const char *p = (const char *)(inBuf + policyOff);
    size_t maxLen = inSize - policyOff;
    if (maxLen > 128u) maxLen = 128u;
    size_t len = 0u;
    while (len < maxLen && p[len] != '\0') ++len;
    if (len == 0u) return 1;

    if (acm_str_contains(p, len, "Watch") ||
        acm_str_contains(p, len, "Companion") ||
        acm_str_contains(p, len, "TouchID") ||
        acm_str_contains(p, len, "FaceID")) {
        return 0;
    }
    if (acm_str_contains(p, len, "Biometrics") && !acm_str_contains(p, len, "Passcode")) {
        return 0;
    }
    return 1;
}

static uint32_t read_le32(const uint8_t p[4]) {
    return ((uint32_t)p[0]) |
           ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) |
           ((uint32_t)p[3] << 24);
}

static int32_t context_set_data(MinimalACMContextSlot *ctx,
                                uint32_t dataType,
                                const uint8_t *bytes,
                                uint32_t len) {
    if (!ctx || len > MINIMAL_ACM_MAX_CTX_DATA_LEN) {
        return kMinimalACMStatusInvalidParam;
    }
    MinimalACMContextDataSlot *existing = NULL;
    MinimalACMContextDataSlot *freeSlot = NULL;
    for (uint32_t i = 0; i < MINIMAL_ACM_MAX_CTX_DATA; ++i) {
        if (ctx->data[i].inUse && ctx->data[i].dataType == dataType) {
            existing = &ctx->data[i];
            break;
        }
        if (!ctx->data[i].inUse && !freeSlot) {
            freeSlot = &ctx->data[i];
        }
    }
    /* len == 0 clears and securely wipes the data slot (e.g. setCredential:nil). */
    if (len == 0u) {
        if (existing) {
            memset(existing, 0, sizeof(*existing));
        }
        return kMinimalACMStatusSuccess;
    }
    MinimalACMContextDataSlot *target = existing ? existing : freeSlot;
    if (!target) {
        return kMinimalACMStatusNoMemory;
    }
    memset(target->bytes, 0, sizeof(target->bytes));
    target->inUse = true;
    target->dataType = dataType;
    target->len = len;
    if (bytes) {
        memcpy(target->bytes, bytes, len);
    }
    return kMinimalACMStatusSuccess;
}

static void write_le16(uint8_t p[2], uint16_t v) {
    p[0] = (uint8_t)(v & 0xffu);
    p[1] = (uint8_t)((v >> 8) & 0xffu);
}

static void write_le32(uint8_t p[4], uint32_t v) {
    p[0] = (uint8_t)(v & 0xffu);
    p[1] = (uint8_t)((v >> 8) & 0xffu);
    p[2] = (uint8_t)((v >> 16) & 0xffu);
    p[3] = (uint8_t)((v >> 24) & 0xffu);
}

static int32_t env_set_var(MinimalACMRegistry *reg,
                           uint32_t varId,
                           const uint8_t *bytes,
                           size_t len) {
    if (!reg || len > MINIMAL_ACM_MAX_ENV_LEN) {
        return kMinimalACMStatusInvalidParam;
    }
    MinimalACMEnvSlot *target = NULL;
    for (uint32_t i = 0; i < MINIMAL_ACM_MAX_ENV_VARS; ++i) {
        if (reg->envVars[i].inUse && reg->envVars[i].varId == varId) {
            target = &reg->envVars[i];
            break;
        }
        if (!reg->envVars[i].inUse && !target) {
            target = &reg->envVars[i];
        }
    }
    if (!target) {
        return kMinimalACMStatusNoMemory;
    }
    target->inUse = true;
    target->varId = varId;
    target->len = (uint32_t)len;
    if (len > 0u && bytes) {
        memcpy(target->bytes, bytes, len);
    }
    return kMinimalACMStatusSuccess;
}

static int32_t env_get_var(const MinimalACMRegistry *reg,
                           uint32_t varId,
                           uint8_t *outBuf,
                           size_t outCap,
                           size_t *inOutSize) {
    if (!reg || !outBuf || !inOutSize || outCap == 0u) {
        return kMinimalACMStatusInvalidParam;
    }

    if (varId == MINIMAL_ACM_ENV_VAR_POOL_INFO) {
        if (outCap < MINIMAL_ACM_POOL_INFO_OUTSIZE) {
            *inOutSize = 0u;
            return kMinimalACMStatusInvalidParam;
        }
        /*
         * Matches 26C5035r DataProvider_var69 (0xfffffe000903f928):
         *   [0..1]  = 256 (0x0100) max total contexts
         *   [2..3]  = 192 (0x00c0) max disposable contexts
         *   [4..5]  = active total contexts
         *   [6..7]  = active disposable contexts
         *   [8..9]  = active persistent contexts (0)
         *   [10..25] = age bucket counts (0)
         */
        uint8_t resp[MINIMAL_ACM_POOL_INFO_OUTSIZE];
        memset(resp, 0, sizeof(resp));
        uint16_t active = (uint16_t)minimal_acm_context_active_count(reg);
        write_le16(resp + 0, (uint16_t)MINIMAL_ACM_MAX_CONTEXTS);
        write_le16(resp + 2, (uint16_t)((MINIMAL_ACM_MAX_CONTEXTS * 3u) / 4u));
        write_le16(resp + 4, active);
        write_le16(resp + 6, active);
        memcpy(outBuf, resp, sizeof(resp));
        *inOutSize = sizeof(resp);
        return kMinimalACMStatusSuccess;
    }

    for (uint32_t i = 0; i < MINIMAL_ACM_MAX_ENV_VARS; ++i) {
        if (reg->envVars[i].inUse && reg->envVars[i].varId == varId) {
            size_t copyLen = reg->envVars[i].len < outCap ? reg->envVars[i].len : outCap;
            if (copyLen > 0u) {
                memcpy(outBuf, reg->envVars[i].bytes, copyLen);
            }
            *inOutSize = copyLen;
            return kMinimalACMStatusSuccess;
        }
    }

    *inOutSize = 0u;
    return kMinimalACMStatusNotFound;
}

static int32_t context_get_data(MinimalACMContextSlot *ctx,
                                uint32_t dataType,
                                uint32_t propertyId,
                                bool getSizeOnly,
                                uint8_t *outBuf,
                                size_t outCap,
                                size_t *inOutSize) {
    if (!ctx || !outBuf || !inOutSize || outCap == 0u) {
        return kMinimalACMStatusInvalidParam;
    }

    /*
     * Fail-closed for data property queries (ACMContextGetDataProperty):
     * returning unparsed seed bytes here causes coreauthd to crash when
     * decoding typed properties.
     */
    if (propertyId != 0u) {
        *inOutSize = 0u;
        return kMinimalACMStatusNotFound;
    }

    MinimalACMContextDataSlot *slot = NULL;
    for (uint32_t i = 0; i < MINIMAL_ACM_MAX_CTX_DATA; ++i) {
        if (ctx->data[i].inUse && ctx->data[i].dataType == dataType) {
            slot = &ctx->data[i];
            break;
        }
    }
    if (!slot) {
        /*
         * Per 26C5035r DataType table (0xfffffe000cb1a998), only types 13 and 14
         * have dynamic generator callbacks (flags=0x0a, e.g. credentialEncodingSeed).
         * All other unset data types must return NotFound.
         */
        if (dataType != 13u && dataType != 14u) {
            *inOutSize = 0u;
            return kMinimalACMStatusNotFound;
        }
        uint8_t seed[32];
        uint64_t mix = (ctx->handleId * 0x9e3779b97f4a7c15ULL) ^ ((uint64_t)dataType << 16) ^ 0x554b4501ULL;
        for (size_t i = 0; i < sizeof(seed); ++i) {
            mix ^= mix >> 12;
            mix ^= mix << 25;
            mix ^= mix >> 27;
            uint8_t b = (uint8_t)((mix * 0x2545f4914f6cdd1dULL) >> 56);
            seed[i] = (b == 0u) ? (uint8_t)(i + 1u) : b;
        }
        int32_t rc = context_set_data(ctx, dataType, seed, (uint32_t)sizeof(seed));
        if (rc != kMinimalACMStatusSuccess) {
            return rc;
        }
        for (uint32_t i = 0; i < MINIMAL_ACM_MAX_CTX_DATA; ++i) {
            if (ctx->data[i].inUse && ctx->data[i].dataType == dataType) {
                slot = &ctx->data[i];
                break;
            }
        }
        if (!slot) return kMinimalACMStatusNoMemory;
    }

    if (getSizeOnly) {
        if (outCap < 4u) {
            *inOutSize = 0u;
            return kMinimalACMStatusInvalidParam;
        }
        write_le32(outBuf, slot->len);
        *inOutSize = 4u;
        return kMinimalACMStatusSuccess;
    }

    size_t copyLen = slot->len < outCap ? slot->len : outCap;
    if (copyLen > 0u) {
        memcpy(outBuf, slot->bytes, copyLen);
    }
    *inOutSize = copyLen;
    return kMinimalACMStatusSuccess;
}

static void acm_expire_if_stale(MinimalACMContextSlot *ctx, uint64_t nowSec) {
    if (!ctx || nowSec == 0u || ctx->verifiedAtSec == 0u) return;
    if (nowSec < ctx->verifiedAtSec ||
        (nowSec - ctx->verifiedAtSec) > (uint64_t)MINIMAL_ACM_CRED_TTL_SECONDS) {
        ctx->credTypesMask &= ~((1u << 1) | (1u << 2));
        ctx->verifiedAtSec = 0u;
        (void)context_set_data(ctx, 1u, NULL, 0u);
    }
}

int32_t minimal_acm_registry_perform_command_ex(MinimalACMRegistry *reg,
                                                uint32_t mode,
                                                uint64_t nowSec,
                                                const void *inBuf,
                                                size_t inSize,
                                                void *outBuf,
                                                size_t *inOutSize,
                                                uint32_t ioFlags,
                                                MinimalACMCommandHeader *outHdr,
                                                bool *shouldLog,
                                                uint32_t *hitCount,
                                                bool *isNewEntry) {
    if (shouldLog) *shouldLog = false;
    if (hitCount) *hitCount = 0;
    if (isNewEntry) *isNewEntry = false;
    if (outHdr) memset(outHdr, 0, sizeof(*outHdr));

    if (!reg || !inBuf || inSize < MINIMAL_ACM_MIN_COMMAND_SIZE ||
        inSize > MINIMAL_ACM_MAX_COMMAND_SIZE) {
        return kMinimalACMStatusInvalidParam;
    }

    const size_t outCap = (outBuf && inOutSize) ? *inOutSize : 0;

    MinimalACMCommandHeader hdr;
    memcpy(&hdr, inBuf, sizeof(hdr));
    if (outHdr) *outHdr = hdr;

    reg->totalPerformCommands++;
    const uint32_t hits = record_audit(reg, hdr.command, hdr.version,
                                       (uint32_t)inSize, (uint32_t)outCap,
                                       ioFlags, (const uint8_t *)inBuf,
                                       isNewEntry);
    if (hitCount) *hitCount = hits;
    if (shouldLog) {
        *shouldLog = (hits <= 8u) || ((hits % 64u) == 0u);
    }

    /*
     * Mode 3 (minimal context lifecycle):
     *   - 0x16 (22): feature probe -> 1 zero byte
     *   - 0x24 (36) / 0x34 (52): ACMContextCreate -> 21 bytes (16B handle + 1B flag + 4B info)
     *   - 0x01 (1):  ACMContextCreateLegacy -> 17 bytes (16B handle + 1B flag)
     *   - 0x02 (2):  ACMContextDelete -> free 16B handle, 0 bytes out
     * Everything else remains Fail-Closed (kMinimalACMStatusNotSupported) while
     * still being audited in MinimalACMAudit.
     */
    if (mode >= 3u) {
        switch (hdr.command) {
        case kMinimalACMCmdFeatureProbe:
            if (outBuf && inOutSize && outCap >= 1u) {
                ((uint8_t *)outBuf)[0] = 0u;
                *inOutSize = 1u;
                return kMinimalACMStatusSuccess;
            }
            return kMinimalACMStatusInvalidParam;

        case kMinimalACMCmdContextCreate:
        case kMinimalACMCmdContextCreateFlags:
            if (outBuf && inOutSize && outCap >= MINIMAL_ACM_CREATE_OUTSIZE) {
                uint8_t resp[MINIMAL_ACM_CREATE_OUTSIZE];
                memset(resp, 0, sizeof(resp));
                if (!minimal_acm_context_create_bytes(reg, 0u, hdr.command, resp)) {
                    *inOutSize = 0u;
                    return kMinimalACMStatusNoMemory;
                }
                resp[16] = 0u; /* context flags byte */
                resp[17] = 1u; /* non-zero generation/info */
                memcpy(outBuf, resp, sizeof(resp));
                *inOutSize = sizeof(resp);
                return kMinimalACMStatusSuccess;
            }
            if (inOutSize) *inOutSize = 0u;
            return kMinimalACMStatusInvalidParam;

        case kMinimalACMCmdContextCreateLegacy:
            if (outBuf && inOutSize && outCap >= MINIMAL_ACM_CREATE_LEGACY_OUTSIZE) {
                uint8_t resp[MINIMAL_ACM_CREATE_LEGACY_OUTSIZE];
                memset(resp, 0, sizeof(resp));
                if (!minimal_acm_context_create_bytes(reg, 0u, hdr.command, resp)) {
                    *inOutSize = 0u;
                    return kMinimalACMStatusNoMemory;
                }
                resp[16] = 0u;
                memcpy(outBuf, resp, sizeof(resp));
                *inOutSize = sizeof(resp);
                return kMinimalACMStatusSuccess;
            }
            if (inOutSize) *inOutSize = 0u;
            return kMinimalACMStatusInvalidParam;

        case kMinimalACMCmdContextDelete:
            if (inSize >= MINIMAL_ACM_MIN_COMMAND_SIZE + MINIMAL_ACM_HANDLE_SIZE) {
                const uint8_t *handle =
                    ((const uint8_t *)inBuf) + MINIMAL_ACM_MIN_COMMAND_SIZE;
                (void)minimal_acm_context_delete_bytes(reg, handle);
                if (inOutSize) *inOutSize = 0u;
                return kMinimalACMStatusSuccess;
            }
            if (inOutSize) *inOutSize = 0u;
            return kMinimalACMStatusInvalidParam;

        case kMinimalACMCmdContextActivate:
            if (inSize >= MINIMAL_ACM_MIN_COMMAND_SIZE + MINIMAL_ACM_HANDLE_SIZE) {
                const uint8_t *handle =
                    ((const uint8_t *)inBuf) + MINIMAL_ACM_MIN_COMMAND_SIZE;
                if (inOutSize) *inOutSize = 0u;
                return minimal_acm_context_exists_bytes(reg, handle)
                           ? kMinimalACMStatusSuccess
                           : kMinimalACMStatusNotFound;
            }
            if (inOutSize) *inOutSize = 0u;
            return kMinimalACMStatusInvalidParam;

        case kMinimalACMCmdVerifyPolicy:
            if (inSize >= MINIMAL_ACM_MIN_COMMAND_SIZE + MINIMAL_ACM_HANDLE_SIZE &&
                outBuf && inOutSize && outCap >= MINIMAL_ACM_VERIFY_POLICY_OUTSIZE) {
                const uint8_t *handle =
                    ((const uint8_t *)inBuf) + MINIMAL_ACM_MIN_COMMAND_SIZE;
                MinimalACMContextSlot *ctx = find_context_by_bytes(reg, handle);
                if (!ctx) {
                    *inOutSize = 0u;
                    return kMinimalACMStatusNotFound;
                }
                /*
                 * Verified credential reuse:
                 *   ONLY satisfied when `ctx->credTypesMask & (1u << 1)` was set
                 *   by `minimal_acm_context_attach_verified_passphrase()` after
                 *   real MinimalAppleSEP verification AND the policy permits
                 *   passcode satisfaction (biometrics-only / watch stay Fail-Closed).
                 *   out[0..3]   = satisfied (1 or 0)
                 *   out[4..7]   = 1 (leaf credential requirement type)
                 *   out[8..11]  = state (2 = satisfied, 0 = unsatisfied)
                 *   out[12..15] = 0 (priority)
                 *   out[16..19] = 0 (payload length = 0)
                 */
                uint8_t resp[MINIMAL_ACM_VERIFY_POLICY_OUTSIZE];
                memset(resp, 0, sizeof(resp));
                acm_expire_if_stale(ctx, nowSec);
                bool satisfied = ((ctx->credTypesMask & (1u << 1)) != 0u) &&
                                 acm_policy_allows_passcode_reuse((const uint8_t *)inBuf, inSize);
                write_le32(resp + 0, satisfied ? 1u : 0u);
                write_le32(resp + 4, 1u);
                write_le32(resp + 8, satisfied ? 2u : 0u);
                memcpy(outBuf, resp, sizeof(resp));
                *inOutSize = sizeof(resp);
                return kMinimalACMStatusSuccess;
            }
            if (inOutSize) *inOutSize = 0u;
            return kMinimalACMStatusInvalidParam;

        case kMinimalACMCmdContainsCredType:
            if (inSize >= MINIMAL_ACM_CRED_QUERY_INSIZE &&
                outBuf && inOutSize && outCap >= MINIMAL_ACM_CRED_QUERY_OUTSIZE) {
                const uint8_t *p = (const uint8_t *)inBuf;
                MinimalACMContextSlot *ctx =
                    find_context_by_bytes(reg, p + MINIMAL_ACM_MIN_COMMAND_SIZE);
                if (!ctx) {
                    *inOutSize = 0u;
                    return kMinimalACMStatusNotFound;
                }
                acm_expire_if_stale(ctx, nowSec);
                uint32_t credType = read_le32(p + 24);
                uint32_t present = (credType < 32u && ((ctx->credTypesMask & (1u << credType)) != 0u)) ? 1u : 0u;
                write_le32((uint8_t *)outBuf, present);
                *inOutSize = MINIMAL_ACM_CRED_QUERY_OUTSIZE;
                return kMinimalACMStatusSuccess;
            }
            if (inOutSize) *inOutSize = 0u;
            return kMinimalACMStatusInvalidParam;

        case kMinimalACMCmdRemoveCredByType:
            if (inSize >= MINIMAL_ACM_CRED_QUERY_INSIZE) {
                const uint8_t *p = (const uint8_t *)inBuf;
                MinimalACMContextSlot *ctx =
                    find_context_by_bytes(reg, p + MINIMAL_ACM_MIN_COMMAND_SIZE);
                if (!ctx) {
                    if (inOutSize) *inOutSize = 0u;
                    return kMinimalACMStatusNotFound;
                }
                uint32_t credType = read_le32(p + 24);
                if (credType < 32u) {
                    ctx->credTypesMask &= ~(1u << credType);
                }
                if (credType == 1u || credType == 2u) {
                    ctx->credTypesMask &= ~((1u << 1) | (1u << 2));
                    ctx->verifiedAtSec = 0u;
                    (void)context_set_data(ctx, 1u, NULL, 0u);
                }
                if (inOutSize) *inOutSize = 0u;
                return kMinimalACMStatusSuccess;
            }
            if (inOutSize) *inOutSize = 0u;
            return kMinimalACMStatusInvalidParam;

        case kMinimalACMCmdContextSetData:
            if (inSize >= MINIMAL_ACM_SET_DATA_HDR_SIZE) {
                const uint8_t *p = (const uint8_t *)inBuf;
                MinimalACMContextSlot *ctx =
                    find_context_by_bytes(reg, p + MINIMAL_ACM_MIN_COMMAND_SIZE);
                if (!ctx) {
                    if (inOutSize) *inOutSize = 0u;
                    return kMinimalACMStatusNotFound;
                }
                uint32_t dataType = read_le32(p + 24);
                uint32_t dataLen = read_le32(p + 28);
                if (MINIMAL_ACM_SET_DATA_HDR_SIZE + (size_t)dataLen > inSize) {
                    if (inOutSize) *inOutSize = 0u;
                    return kMinimalACMStatusInvalidParam;
                }
                if (inOutSize) *inOutSize = 0u;
                /* Unverified SetData (or len==0 clear) for passphrase/transport data MUST drop prior verified bit. */
                if (dataType == 1u || dataType == 7u) {
                    ctx->credTypesMask &= ~((1u << 1) | (1u << 2));
                    ctx->verifiedAtSec = 0u;
                }
                return context_set_data(ctx, dataType,
                                        p + MINIMAL_ACM_SET_DATA_HDR_SIZE,
                                        dataLen);
            }
            if (inOutSize) *inOutSize = 0u;
            return kMinimalACMStatusInvalidParam;

        case kMinimalACMCmdContextCreateExtForm:
            if (inSize >= MINIMAL_ACM_MIN_COMMAND_SIZE + MINIMAL_ACM_HANDLE_SIZE &&
                outBuf && inOutSize && outCap >= MINIMAL_ACM_CREATE_EXT_OUTSIZE) {
                const uint8_t *handle =
                    ((const uint8_t *)inBuf) + MINIMAL_ACM_MIN_COMMAND_SIZE;
                if (!minimal_acm_context_exists_bytes(reg, handle)) {
                    *inOutSize = 0u;
                    return kMinimalACMStatusNotFound;
                }
                /*
                 * 26C5035r _LibCall_ACMContextCreateWithExternalForm:
                 *   out[0..3] = 1 (valid context)
                 *   out[4]    = 0 (flags)
                 *   out[5..8] = 1 (generation/info)
                 */
                uint8_t resp[MINIMAL_ACM_CREATE_EXT_OUTSIZE];
                memset(resp, 0, sizeof(resp));
                write_le32(resp + 0, 1u);
                resp[4] = 0u;
                write_le32(resp + 5, 1u);
                memcpy(outBuf, resp, sizeof(resp));
                *inOutSize = sizeof(resp);
                return kMinimalACMStatusSuccess;
            }
            if (inOutSize) *inOutSize = 0u;
            return kMinimalACMStatusInvalidParam;

        case kMinimalACMCmdContextCreateExtLeg:
            if (inSize >= MINIMAL_ACM_MIN_COMMAND_SIZE + MINIMAL_ACM_HANDLE_SIZE &&
                outBuf && inOutSize && outCap >= MINIMAL_ACM_CREATE_EXT_LEG_OUT) {
                const uint8_t *handle =
                    ((const uint8_t *)inBuf) + MINIMAL_ACM_MIN_COMMAND_SIZE;
                if (!minimal_acm_context_exists_bytes(reg, handle)) {
                    *inOutSize = 0u;
                    return kMinimalACMStatusNotFound;
                }
                uint8_t resp[MINIMAL_ACM_CREATE_EXT_LEG_OUT];
                memset(resp, 0, sizeof(resp));
                write_le32(resp + 0, 1u);
                resp[4] = 0u;
                memcpy(outBuf, resp, sizeof(resp));
                *inOutSize = sizeof(resp);
                return kMinimalACMStatusSuccess;
            }
            if (inOutSize) *inOutSize = 0u;
            return kMinimalACMStatusInvalidParam;

        case kMinimalACMCmdContextGetData:
            if (inSize >= MINIMAL_ACM_GET_DATA_MIN_SIZE && outBuf && inOutSize && outCap > 0u) {
                const uint8_t *p = (const uint8_t *)inBuf;
                MinimalACMContextSlot *ctx =
                    find_context_by_bytes(reg, p + MINIMAL_ACM_MIN_COMMAND_SIZE);
                if (!ctx) {
                    *inOutSize = 0u;
                    return kMinimalACMStatusNotFound;
                }
                uint32_t rawType = read_le32(p + 24);
                uint32_t dataType = rawType & 0xffffu;
                uint32_t propertyId = (rawType >> 16) & 0xffffu;
                bool getSizeOnly = (p[28] != 0u);
                return context_get_data(ctx, dataType, propertyId, getSizeOnly,
                                        (uint8_t *)outBuf, outCap, inOutSize);
            }
            if (inOutSize) *inOutSize = 0u;
            return kMinimalACMStatusInvalidParam;

        case kMinimalACMCmdGetEnvVar:
            if (inSize >= MINIMAL_ACM_ENV_HDR_SIZE && outBuf && inOutSize && outCap > 0u) {
                const uint8_t *p = (const uint8_t *)inBuf;
                uint32_t varId = read_le32(p + MINIMAL_ACM_MIN_COMMAND_SIZE);
                return env_get_var(reg, varId, (uint8_t *)outBuf, outCap, inOutSize);
            }
            if (inOutSize) *inOutSize = 0u;
            return kMinimalACMStatusInvalidParam;

        case kMinimalACMCmdSetEnvVar:
            if (inSize >= MINIMAL_ACM_ENV_HDR_SIZE) {
                const uint8_t *p = (const uint8_t *)inBuf;
                uint32_t varId = read_le32(p + MINIMAL_ACM_MIN_COMMAND_SIZE);
                size_t valLen = inSize - MINIMAL_ACM_ENV_HDR_SIZE;
                if (inOutSize) *inOutSize = 0u;
                return env_set_var(reg, varId, p + MINIMAL_ACM_ENV_HDR_SIZE, valLen);
            }
            if (inOutSize) *inOutSize = 0u;
            return kMinimalACMStatusInvalidParam;

        default:
            break;
        }
    }

    if (inOutSize) *inOutSize = 0u;
    return kMinimalACMStatusNotSupported;
}

int32_t minimal_acm_registry_perform_command(MinimalACMRegistry *reg,
                                             uint32_t mode,
                                             const void *inBuf,
                                             size_t inSize,
                                             void *outBuf,
                                             size_t *inOutSize,
                                             uint32_t ioFlags,
                                             MinimalACMCommandHeader *outHdr,
                                             bool *shouldLog,
                                             uint32_t *hitCount,
                                             bool *isNewEntry) {
    return minimal_acm_registry_perform_command_ex(reg, mode, 0u, inBuf, inSize,
                                                   outBuf, inOutSize, ioFlags,
                                                   outHdr, shouldLog, hitCount, isNewEntry);
}

static size_t append_str(char *buf, size_t cap, size_t pos, const char *s) {
    while (*s && pos + 1 < cap) {
        buf[pos++] = *s++;
    }
    return pos;
}

static size_t append_u32_dec(char *buf, size_t cap, size_t pos, uint32_t v) {
    char tmp[12];
    size_t n = 0;
    do {
        tmp[n++] = (char)('0' + (v % 10u));
        v /= 10u;
    } while (v != 0 && n < sizeof(tmp));
    while (n > 0 && pos + 1 < cap) {
        buf[pos++] = tmp[--n];
    }
    return pos;
}

static size_t append_hex_u32(char *buf, size_t cap, size_t pos, uint32_t v, unsigned digits) {
    static const char kHex[] = "0123456789abcdef";
    for (unsigned i = 0; i < digits && pos + 1 < cap; ++i) {
        unsigned shift = (digits - 1u - i) * 4u;
        buf[pos++] = kHex[(v >> shift) & 0xfu];
    }
    return pos;
}

size_t minimal_acm_registry_format_audit(const MinimalACMRegistry *reg,
                                         char *buf,
                                         size_t bufSize) {
    if (!buf || bufSize == 0) return 0;
    buf[0] = '\0';
    if (!reg) return 0;

    static const char kHex[] = "0123456789abcdef";
    size_t pos = 0;
    for (uint32_t i = 0; i < MINIMAL_ACM_MAX_AUDIT_ENTRIES; ++i) {
        const MinimalACMAuditEntry *e = &reg->audit[i];
        if (!e->used) continue;
        if (pos > 0) pos = append_str(buf, bufSize, pos, " | ");
        pos = append_str(buf, bufSize, pos, "cmd=0x");
        pos = append_hex_u32(buf, bufSize, pos, e->command, 2);
        pos = append_str(buf, bufSize, pos, " ver=0x");
        pos = append_hex_u32(buf, bufSize, pos, e->version, 8);
        pos = append_str(buf, bufSize, pos, " in=");
        pos = append_u32_dec(buf, bufSize, pos, e->lastInSize);
        pos = append_str(buf, bufSize, pos, " out=");
        pos = append_u32_dec(buf, bufSize, pos, e->lastOutSize);
        pos = append_str(buf, bufSize, pos, " flg=");
        pos = append_u32_dec(buf, bufSize, pos, e->lastFlags);
        pos = append_str(buf, bufSize, pos, " hits=");
        pos = append_u32_dec(buf, bufSize, pos, e->hitCount);
        pos = append_str(buf, bufSize, pos, " hex=[");
        for (uint8_t j = 0; j < e->firstHexLen && pos + 3 < bufSize; ++j) {
            if (j > 0) buf[pos++] = ' ';
            buf[pos++] = kHex[e->firstHex[j] >> 4];
            buf[pos++] = kHex[e->firstHex[j] & 0xfu];
        }
        pos = append_str(buf, bufSize, pos, "]");
        if (pos + 24 >= bufSize) break;
    }
    buf[pos] = '\0';
    return pos;
}

uint64_t minimal_acm_registry_query_double_click(MinimalACMRegistry *reg) {
    if (!reg) return 0;
    reg->totalDoubleClicks++;
    return reg->doubleClickCount;
}

uint64_t minimal_acm_registry_get_logging_level(MinimalACMRegistry *reg) {
    if (!reg) return 0;
    reg->totalLogLevelQueries++;
    return reg->loggingLevel;
}

static void encode_handle_bytes(uint64_t id, uint8_t out[MINIMAL_ACM_HANDLE_SIZE]) {
    static const uint8_t kMagic[8] = { 'U', 'K', 'E', 'A', 'C', 'M', 0x01u, 0x00u };
    memcpy(out, kMagic, 8u);
    for (unsigned i = 0; i < 8u; ++i) {
        out[8u + i] = (uint8_t)((id >> (i * 8u)) & 0xffu);
    }
}

bool minimal_acm_context_create_bytes(MinimalACMRegistry *reg,
                                      uint32_t ownerPid,
                                      uint32_t flags,
                                      uint8_t outHandle[MINIMAL_ACM_HANDLE_SIZE]) {
    if (!reg || !outHandle) return false;
    for (uint32_t i = 0; i < MINIMAL_ACM_MAX_CONTEXTS; ++i) {
        if (!reg->contexts[i].inUse) {
            uint64_t id = reg->nextHandleId++;
            if (id == 0) id = reg->nextHandleId++;
            memset(&reg->contexts[i], 0, sizeof(reg->contexts[i]));
            reg->contexts[i].inUse = true;
            reg->contexts[i].handleId = id;
            encode_handle_bytes(id, reg->contexts[i].handleBytes);
            reg->contexts[i].ownerPid = ownerPid;
            reg->contexts[i].flags = flags;
            memcpy(outHandle, reg->contexts[i].handleBytes, MINIMAL_ACM_HANDLE_SIZE);
            return true;
        }
    }
    return false;
}

uint64_t minimal_acm_context_create(MinimalACMRegistry *reg,
                                    uint32_t ownerPid,
                                    uint32_t flags) {
    uint8_t bytes[MINIMAL_ACM_HANDLE_SIZE];
    if (!minimal_acm_context_create_bytes(reg, ownerPid, flags, bytes)) {
        return 0;
    }
    return reg->nextHandleId - 1u;
}

bool minimal_acm_context_exists(const MinimalACMRegistry *reg, uint64_t handleId) {
    if (!reg || handleId == 0) return false;
    for (uint32_t i = 0; i < MINIMAL_ACM_MAX_CONTEXTS; ++i) {
        if (reg->contexts[i].inUse && reg->contexts[i].handleId == handleId) {
            return true;
        }
    }
    return false;
}

bool minimal_acm_context_exists_bytes(const MinimalACMRegistry *reg,
                                      const uint8_t handle[MINIMAL_ACM_HANDLE_SIZE]) {
    if (!reg || !handle) return false;
    for (uint32_t i = 0; i < MINIMAL_ACM_MAX_CONTEXTS; ++i) {
        if (reg->contexts[i].inUse &&
            memcmp(reg->contexts[i].handleBytes, handle, MINIMAL_ACM_HANDLE_SIZE) == 0) {
            return true;
        }
    }
    return false;
}

bool minimal_acm_context_delete(MinimalACMRegistry *reg, uint64_t handleId) {
    if (!reg || handleId == 0) return false;
    for (uint32_t i = 0; i < MINIMAL_ACM_MAX_CONTEXTS; ++i) {
        if (reg->contexts[i].inUse && reg->contexts[i].handleId == handleId) {
            memset(&reg->contexts[i], 0, sizeof(reg->contexts[i]));
            return true;
        }
    }
    return false;
}

bool minimal_acm_context_delete_bytes(MinimalACMRegistry *reg,
                                      const uint8_t handle[MINIMAL_ACM_HANDLE_SIZE]) {
    if (!reg || !handle) return false;
    for (uint32_t i = 0; i < MINIMAL_ACM_MAX_CONTEXTS; ++i) {
        if (reg->contexts[i].inUse &&
            memcmp(reg->contexts[i].handleBytes, handle, MINIMAL_ACM_HANDLE_SIZE) == 0) {
            memset(&reg->contexts[i], 0, sizeof(reg->contexts[i]));
            return true;
        }
    }
    return false;
}

uint32_t minimal_acm_context_active_count(const MinimalACMRegistry *reg) {
    if (!reg) return 0;
    uint32_t n = 0;
    for (uint32_t i = 0; i < MINIMAL_ACM_MAX_CONTEXTS; ++i) {
        if (reg->contexts[i].inUse) ++n;
    }
    return n;
}

/* ---------------- Pure-integer HKDF-SHA256 + AES-256-GCM (dataType=7 v2) ---------------- */
static void acm_secure_zero(void *ptr, size_t len) {
    volatile uint8_t *p = (volatile uint8_t *)ptr;
    while (len--) *p++ = 0u;
}

static int acm_ct_memeq(const uint8_t *a, const uint8_t *b, size_t len) {
    uint8_t diff = 0u;
    for (size_t i = 0; i < len; ++i) diff |= (uint8_t)(a[i] ^ b[i]);
    return diff == 0u;
}

static inline uint32_t acm_rotr32(uint32_t x, unsigned n) {
    return (x >> n) | (x << (32u - n));
}

typedef struct {
    uint32_t state[8];
    uint64_t bitlen;
    uint8_t  data[64];
    size_t   datalen;
} AcmSha256Ctx;

static const uint32_t kAcmSha256K[64] = {
    0x428a2f98u, 0x71374491u, 0xb5c0fbcfu, 0xe9b5dba5u, 0x3956c25bu, 0x59f111f1u, 0x923f82a4u, 0xab1c5ed5u,
    0xd807aa98u, 0x12835b01u, 0x243185beu, 0x550c7dc3u, 0x72be5d74u, 0x80deb1feu, 0x9bdc06a7u, 0xc19bf174u,
    0xe49b69c1u, 0xefbe4786u, 0x0fc19dc6u, 0x240ca1ccu, 0x2de92c6fu, 0x4a7484aau, 0x5cb0a9dcu, 0x76f988dau,
    0x983e5152u, 0xa831c66du, 0xb00327c8u, 0xbf597fc7u, 0xc6e00bf3u, 0xd5a79147u, 0x06ca6351u, 0x14292967u,
    0x27b70a85u, 0x2e1b2138u, 0x4d2c6dfcu, 0x53380d13u, 0x650a7354u, 0x766a0abbu, 0x81c2c92eu, 0x92722c85u,
    0xa2bfe8a1u, 0xa81a664bu, 0xc24b8b70u, 0xc76c51a3u, 0xd192e819u, 0xd6990624u, 0xf40e3585u, 0x106aa070u,
    0x19a4c116u, 0x1e376c08u, 0x2748774cu, 0x34b0bcb5u, 0x391c0cb3u, 0x4ed8aa4au, 0x5b9cca4fu, 0x682e6ff3u,
    0x748f82eeu, 0x78a5636fu, 0x84c87814u, 0x8cc70208u, 0x90befffau, 0xa4506cebu, 0xbef9a3f7u, 0xc67178f2u
};

static void acm_sha256_transform(AcmSha256Ctx *ctx, const uint8_t block[64]) {
    uint32_t m[64];
    for (int i = 0; i < 16; ++i) {
        m[i] = ((uint32_t)block[i * 4 + 0] << 24) | ((uint32_t)block[i * 4 + 1] << 16) |
               ((uint32_t)block[i * 4 + 2] << 8)  | ((uint32_t)block[i * 4 + 3]);
    }
    for (int i = 16; i < 64; ++i) {
        uint32_t s0 = acm_rotr32(m[i - 15], 7) ^ acm_rotr32(m[i - 15], 18) ^ (m[i - 15] >> 3);
        uint32_t s1 = acm_rotr32(m[i - 2], 17) ^ acm_rotr32(m[i - 2], 19) ^ (m[i - 2] >> 10);
        m[i] = m[i - 16] + s0 + m[i - 7] + s1;
    }
    uint32_t a = ctx->state[0], b = ctx->state[1], c = ctx->state[2], d = ctx->state[3];
    uint32_t e = ctx->state[4], f = ctx->state[5], g = ctx->state[6], h = ctx->state[7];
    for (int i = 0; i < 64; ++i) {
        uint32_t S1 = acm_rotr32(e, 6) ^ acm_rotr32(e, 11) ^ acm_rotr32(e, 25);
        uint32_t ch = (e & f) ^ ((~e) & g);
        uint32_t t1 = h + S1 + ch + kAcmSha256K[i] + m[i];
        uint32_t S0 = acm_rotr32(a, 2) ^ acm_rotr32(a, 13) ^ acm_rotr32(a, 22);
        uint32_t maj = (a & b) ^ (a & c) ^ (b & c);
        uint32_t t2 = S0 + maj;
        h = g; g = f; f = e; e = d + t1;
        d = c; c = b; b = a; a = t1 + t2;
    }
    ctx->state[0] += a; ctx->state[1] += b; ctx->state[2] += c; ctx->state[3] += d;
    ctx->state[4] += e; ctx->state[5] += f; ctx->state[6] += g; ctx->state[7] += h;
}

static void acm_sha256_init(AcmSha256Ctx *ctx) {
    ctx->datalen = 0u; ctx->bitlen = 0u;
    ctx->state[0] = 0x6a09e667u; ctx->state[1] = 0xbb67ae85u;
    ctx->state[2] = 0x3c6ef372u; ctx->state[3] = 0xa54ff53au;
    ctx->state[4] = 0x510e527fu; ctx->state[5] = 0x9b05688cu;
    ctx->state[6] = 0x1f83d9abu; ctx->state[7] = 0x5be0cd19u;
}

static void acm_sha256_update(AcmSha256Ctx *ctx, const uint8_t *data, size_t len) {
    for (size_t i = 0; i < len; ++i) {
        ctx->data[ctx->datalen++] = data[i];
        if (ctx->datalen == 64u) {
            acm_sha256_transform(ctx, ctx->data);
            ctx->bitlen += 512u;
            ctx->datalen = 0u;
        }
    }
}

static void acm_sha256_final(AcmSha256Ctx *ctx, uint8_t out[32]) {
    size_t i = ctx->datalen;
    ctx->bitlen += (uint64_t)ctx->datalen * 8u;
    ctx->data[i++] = 0x80u;
    if (i > 56u) {
        while (i < 64u) ctx->data[i++] = 0u;
        acm_sha256_transform(ctx, ctx->data);
        i = 0u;
    }
    while (i < 56u) ctx->data[i++] = 0u;
    for (int j = 7; j >= 0; --j) ctx->data[56 + (7 - j)] = (uint8_t)((ctx->bitlen >> (j * 8)) & 0xffu);
    acm_sha256_transform(ctx, ctx->data);
    for (int j = 0; j < 8; ++j) {
        out[j * 4 + 0] = (uint8_t)((ctx->state[j] >> 24) & 0xffu);
        out[j * 4 + 1] = (uint8_t)((ctx->state[j] >> 16) & 0xffu);
        out[j * 4 + 2] = (uint8_t)((ctx->state[j] >> 8) & 0xffu);
        out[j * 4 + 3] = (uint8_t)(ctx->state[j] & 0xffu);
    }
}

static void acm_hmac_sha256(const uint8_t *key, size_t keyLen,
                            const uint8_t *m1, size_t l1,
                            const uint8_t *m2, size_t l2,
                            uint8_t out[32]) {
    uint8_t kpad[64], ipad[64], opad[64], inner[32];
    memset(kpad, 0, sizeof(kpad));
    if (keyLen > 64u) {
        AcmSha256Ctx kc; acm_sha256_init(&kc); acm_sha256_update(&kc, key, keyLen); acm_sha256_final(&kc, kpad);
    } else if (keyLen > 0u) {
        memcpy(kpad, key, keyLen);
    }
    for (size_t i = 0; i < 64u; ++i) { ipad[i] = (uint8_t)(kpad[i] ^ 0x36u); opad[i] = (uint8_t)(kpad[i] ^ 0x5cu); }
    AcmSha256Ctx ic; acm_sha256_init(&ic); acm_sha256_update(&ic, ipad, 64u);
    if (m1 && l1) acm_sha256_update(&ic, m1, l1);
    if (m2 && l2) acm_sha256_update(&ic, m2, l2);
    acm_sha256_final(&ic, inner);
    AcmSha256Ctx oc; acm_sha256_init(&oc); acm_sha256_update(&oc, opad, 64u); acm_sha256_update(&oc, inner, 32u);
    acm_sha256_final(&oc, out);
    acm_secure_zero(kpad, sizeof(kpad)); acm_secure_zero(ipad, sizeof(ipad));
    acm_secure_zero(opad, sizeof(opad)); acm_secure_zero(inner, sizeof(inner));
}

/* Compact pure-integer AES-256 encrypt block + GHASH + AES-256-GCM decrypt */
static const uint8_t kAcmAesSbox[256] = {
    0x63,0x7c,0x77,0x7b,0xf2,0x6b,0x6f,0xc5,0x30,0x01,0x67,0x2b,0xfe,0xd7,0xab,0x76,
    0xca,0x82,0xc9,0x7d,0xfa,0x59,0x47,0xf0,0xad,0xd4,0xa2,0xaf,0x9c,0xa4,0x72,0xc0,
    0xb7,0xfd,0x93,0x26,0x36,0x3f,0xf7,0xcc,0x34,0xa5,0xe5,0xf1,0x71,0xd8,0x31,0x15,
    0x04,0xc7,0x23,0xc3,0x18,0x96,0x05,0x9a,0x07,0x12,0x80,0xe2,0xeb,0x27,0xb2,0x75,
    0x09,0x83,0x2c,0x1a,0x1b,0x6e,0x5a,0xa0,0x52,0x3b,0xd6,0xb3,0x29,0xe3,0x2f,0x84,
    0x53,0xd1,0x00,0xed,0x20,0xfc,0xb1,0x5b,0x6a,0xcb,0xbe,0x39,0x4a,0x4c,0x58,0xcf,
    0xd0,0xef,0xaa,0xfb,0x43,0x4d,0x33,0x85,0x45,0xf9,0x02,0x7f,0x50,0x3c,0x9f,0xa8,
    0x51,0xa3,0x40,0x8f,0x92,0x9d,0x38,0xf5,0xbc,0xb6,0xda,0x21,0x10,0xff,0xf3,0xd2,
    0xcd,0x0c,0x13,0xec,0x5f,0x97,0x44,0x17,0xc4,0xa7,0x7e,0x3d,0x64,0x5d,0x19,0x73,
    0x60,0x81,0x4f,0xdc,0x22,0x2a,0x90,0x88,0x46,0xee,0xb8,0x14,0xde,0x5e,0x0b,0xdb,
    0xe0,0x32,0x3a,0x0a,0x49,0x06,0x24,0x5c,0xc2,0xd3,0xac,0x62,0x91,0x95,0xe4,0x79,
    0xe7,0xc8,0x37,0x6d,0x8d,0xd5,0x4e,0xa9,0x6c,0x56,0xf4,0xea,0x65,0x7a,0xae,0x08,
    0xba,0x78,0x25,0x2e,0x1c,0xa6,0xb4,0xc6,0xe8,0xdd,0x74,0x1f,0x4b,0xbd,0x8b,0x8a,
    0x70,0x3e,0xb5,0x66,0x48,0x03,0xf6,0x0e,0x61,0x35,0x57,0xb9,0x86,0xc1,0x1d,0x9e,
    0xe1,0xf8,0x98,0x11,0x69,0xd9,0x8e,0x94,0x9b,0x1e,0x87,0xe9,0xce,0x55,0x28,0xdf,
    0x8c,0xa1,0x89,0x0d,0xbf,0xe6,0x42,0x68,0x41,0x99,0x2d,0x0f,0xb0,0x54,0xbb,0x16
};

static uint8_t acm_xtime(uint8_t x) {
    return (uint8_t)((x << 1) ^ ((x & 0x80u) ? 0x1bu : 0x00u));
}

static void acm_aes256_expand_key(const uint8_t key[32], uint8_t rk[240]) {
    static const uint8_t kRcon[8] = { 0x01,0x02,0x04,0x08,0x10,0x20,0x40,0x80 };
    memcpy(rk, key, 32u);
    size_t i = 32u;
    unsigned rconIdx = 0u;
    while (i < 240u) {
        uint8_t t[4] = { rk[i - 4], rk[i - 3], rk[i - 2], rk[i - 1] };
        if ((i % 32u) == 0u) {
            uint8_t tmp = t[0];
            t[0] = (uint8_t)(kAcmAesSbox[t[1]] ^ kRcon[rconIdx++]);
            t[1] = kAcmAesSbox[t[2]];
            t[2] = kAcmAesSbox[t[3]];
            t[3] = kAcmAesSbox[tmp];
        } else if ((i % 32u) == 16u) {
            t[0] = kAcmAesSbox[t[0]]; t[1] = kAcmAesSbox[t[1]];
            t[2] = kAcmAesSbox[t[2]]; t[3] = kAcmAesSbox[t[3]];
        }
        for (size_t j = 0; j < 4u; ++j) {
            rk[i] = (uint8_t)(rk[i - 32u] ^ t[j]);
            i++;
        }
    }
}

static void acm_aes256_encrypt_block(const uint8_t rk[240], const uint8_t in[16], uint8_t out[16]) {
    uint8_t s[16];
    for (int i = 0; i < 16; ++i) s[i] = (uint8_t)(in[i] ^ rk[i]);
    for (int round = 1; round <= 14; ++round) {
        for (int i = 0; i < 16; ++i) s[i] = kAcmAesSbox[s[i]];
        uint8_t t;
        t = s[1];  s[1] = s[5];   s[5] = s[9];   s[9] = s[13];  s[13] = t;
        t = s[2];  s[2] = s[10];  s[10] = t;     t = s[6]; s[6] = s[14]; s[14] = t;
        t = s[15]; s[15] = s[11]; s[11] = s[7];  s[7] = s[3];   s[3] = t;
        if (round < 14) {
            for (int c = 0; c < 4; ++c) {
                int idx = c * 4;
                uint8_t a0 = s[idx], a1 = s[idx + 1], a2 = s[idx + 2], a3 = s[idx + 3];
                uint8_t xr = (uint8_t)(a0 ^ a1 ^ a2 ^ a3);
                s[idx + 0] ^= (uint8_t)(xr ^ acm_xtime((uint8_t)(a0 ^ a1)));
                s[idx + 1] ^= (uint8_t)(xr ^ acm_xtime((uint8_t)(a1 ^ a2)));
                s[idx + 2] ^= (uint8_t)(xr ^ acm_xtime((uint8_t)(a2 ^ a3)));
                s[idx + 3] ^= (uint8_t)(xr ^ acm_xtime((uint8_t)(a3 ^ a0)));
            }
        }
        const uint8_t *k = rk + round * 16;
        for (int i = 0; i < 16; ++i) s[i] ^= k[i];
    }
    memcpy(out, s, 16u);
    acm_secure_zero(s, sizeof(s));
}

static void acm_gcm_mult(uint8_t x[16], const uint8_t h[16]) {
    uint8_t z[16], v[16];
    memset(z, 0, sizeof(z));
    memcpy(v, h, sizeof(v));
    for (int i = 0; i < 16; ++i) {
        for (int bit = 7; bit >= 0; --bit) {
            if ((x[i] >> bit) & 1u) {
                for (int j = 0; j < 16; ++j) z[j] ^= v[j];
            }
            uint8_t lsb = (uint8_t)(v[15] & 1u);
            for (int j = 15; j > 0; --j) v[j] = (uint8_t)((v[j] >> 1) | ((v[j - 1] & 1u) << 7));
            v[0] >>= 1;
            if (lsb) v[0] ^= 0xe1u;
        }
    }
    memcpy(x, z, 16u);
}

static void acm_gcm_ghash_update(uint8_t y[16], const uint8_t h[16], const uint8_t *data, size_t len) {
    size_t off = 0u;
    while (off < len) {
        uint8_t blk[16];
        memset(blk, 0, sizeof(blk));
        size_t chunk = (len - off < 16u) ? (len - off) : 16u;
        memcpy(blk, data + off, chunk);
        for (int i = 0; i < 16; ++i) y[i] ^= blk[i];
        acm_gcm_mult(y, h);
        off += chunk;
    }
}

static void acm_put_be64(uint8_t out[8], uint64_t v) {
    for (int i = 0; i < 8; ++i) out[i] = (uint8_t)((v >> (56 - i * 8)) & 0xffu);
}

static void acm_gcm_inc32(uint8_t ctr[16]) {
    uint32_t v = ((uint32_t)ctr[12] << 24) | ((uint32_t)ctr[13] << 16) |
                 ((uint32_t)ctr[14] << 8)  | ((uint32_t)ctr[15]);
    v++;
    ctr[12] = (uint8_t)((v >> 24) & 0xffu);
    ctr[13] = (uint8_t)((v >> 16) & 0xffu);
    ctr[14] = (uint8_t)((v >> 8) & 0xffu);
    ctr[15] = (uint8_t)(v & 0xffu);
}

/*
 * Decrypt LocalAuthenticationCore `ACMDecryptDataEx` v2 (`dataType=7`):
 *   key = HKDF-SHA256(salt=handle[16], ikm=seed[32], info="acm_transport")
 *   blob = [0x02][iv16][ciphertext][tag16] (AES-256-GCM, 16B IV, empty AAD)
 */
static int acm_decrypt_transport_v2(const uint8_t handle[16],
                                    const uint8_t seed[32],
                                    const uint8_t *blob,
                                    size_t blobLen,
                                    uint8_t *outPlain,
                                    size_t outCap,
                                    size_t *outLen) {
    if (!handle || !seed || !blob || !outPlain || !outLen || blobLen < 34u || blob[0] != 0x02u) {
        return 0;
    }
    size_t plainLen = blobLen - 33u;
    if (plainLen == 0u || plainLen > outCap) {
        return 0;
    }

    const uint8_t *iv = blob + 1u;
    const uint8_t *ct = blob + 17u;
    const uint8_t *tag = blob + 17u + plainLen;

    static const uint8_t kInfo[14] = {
        'a','c','m','_','t','r','a','n','s','p','o','r','t', 0x01u
    };
    uint8_t prk[32], aesKey[32], rk[240];
    acm_hmac_sha256(handle, 16u, seed, 32u, NULL, 0u, prk);
    acm_hmac_sha256(prk, 32u, kInfo, sizeof(kInfo), NULL, 0u, aesKey);
    acm_aes256_expand_key(aesKey, rk);

    uint8_t zero[16], h[16], j0[16], lenBlk[16], sTag[16], eJ0[16];
    memset(zero, 0, sizeof(zero));
    acm_aes256_encrypt_block(rk, zero, h);

    /* J0 = GHASH(H, iv16 || 0^64 || 128) */
    memset(j0, 0, sizeof(j0));
    acm_gcm_ghash_update(j0, h, iv, 16u);
    memset(lenBlk, 0, sizeof(lenBlk));
    acm_put_be64(lenBlk + 8, 128ULL);
    acm_gcm_ghash_update(j0, h, lenBlk, 16u);

    /* Authenticate ciphertext (empty AAD): tag = AES(J0) ^ GHASH(H, ct || 0^64 || bitlen(ct)) */
    memset(sTag, 0, sizeof(sTag));
    acm_gcm_ghash_update(sTag, h, ct, plainLen);
    memset(lenBlk, 0, sizeof(lenBlk));
    acm_put_be64(lenBlk + 8, (uint64_t)plainLen * 8ULL);
    acm_gcm_ghash_update(sTag, h, lenBlk, 16u);
    acm_aes256_encrypt_block(rk, j0, eJ0);
    for (int i = 0; i < 16; ++i) sTag[i] ^= eJ0[i];

    int ok = acm_ct_memeq(sTag, tag, 16u);
    if (ok) {
        uint8_t ctr[16], ks[16];
        memcpy(ctr, j0, 16u);
        size_t off = 0u;
        while (off < plainLen) {
            acm_gcm_inc32(ctr);
            acm_aes256_encrypt_block(rk, ctr, ks);
            size_t chunk = (plainLen - off < 16u) ? (plainLen - off) : 16u;
            for (size_t i = 0; i < chunk; ++i) {
                outPlain[off + i] = (uint8_t)(ct[off + i] ^ ks[i]);
            }
            off += chunk;
        }
        *outLen = plainLen;
        acm_secure_zero(ctr, sizeof(ctr));
        acm_secure_zero(ks, sizeof(ks));
    }

    acm_secure_zero(prk, sizeof(prk));
    acm_secure_zero(aesKey, sizeof(aesKey));
    acm_secure_zero(rk, sizeof(rk));
    acm_secure_zero(h, sizeof(h));
    acm_secure_zero(j0, sizeof(j0));
    acm_secure_zero(sTag, sizeof(sTag));
    acm_secure_zero(eJ0, sizeof(eJ0));
    return ok;
}

int32_t minimal_acm_context_copy_passphrase(const MinimalACMRegistry *reg,
                                            const uint8_t handle[MINIMAL_ACM_HANDLE_SIZE],
                                            uint8_t *outPass,
                                            size_t outCap,
                                            size_t *outLen) {
    if (outLen) *outLen = 0u;
    if (!reg || !handle || !outPass || !outLen || outCap == 0u) {
        return kMinimalACMStatusInvalidParam;
    }
    const MinimalACMContextSlot *ctx = NULL;
    for (uint32_t i = 0; i < MINIMAL_ACM_MAX_CONTEXTS; ++i) {
        if (reg->contexts[i].inUse &&
            memcmp(reg->contexts[i].handleBytes, handle, MINIMAL_ACM_HANDLE_SIZE) == 0) {
            ctx = &reg->contexts[i];
            break;
        }
    }
    if (!ctx) {
        return kMinimalACMStatusNotFound;
    }

    const MinimalACMContextDataSlot *dt1 = NULL;
    const MinimalACMContextDataSlot *dt7 = NULL;
    const MinimalACMContextDataSlot *dt13 = NULL;
    for (uint32_t i = 0; i < MINIMAL_ACM_MAX_CTX_DATA; ++i) {
        if (!ctx->data[i].inUse || ctx->data[i].len == 0u) continue;
        if (ctx->data[i].dataType == 1u)  dt1 = &ctx->data[i];
        if (ctx->data[i].dataType == 7u)  dt7 = &ctx->data[i];
        if (ctx->data[i].dataType == 13u) dt13 = &ctx->data[i];
    }

    if (dt1) {
        if (dt1->len > outCap) return kMinimalACMStatusInvalidParam;
        memcpy(outPass, dt1->bytes, dt1->len);
        *outLen = dt1->len;
        return kMinimalACMStatusSuccess;
    }

    if (dt7 && dt13 && dt13->len == 32u && dt7->len >= 34u) {
        if (acm_decrypt_transport_v2(ctx->handleBytes, dt13->bytes,
                                     dt7->bytes, dt7->len,
                                     outPass, outCap, outLen)) {
            return kMinimalACMStatusSuccess;
        }
    }

    return kMinimalACMStatusNotFound;
}

int32_t minimal_acm_context_attach_verified_passphrase_ex(MinimalACMRegistry *reg,
                                                          const uint8_t handle[MINIMAL_ACM_HANDLE_SIZE],
                                                          const uint8_t *pass,
                                                          size_t passLen,
                                                          uint64_t nowSec) {
    if (!reg || !handle || !pass || passLen == 0u || passLen > MINIMAL_ACM_MAX_CTX_DATA_LEN) {
        return kMinimalACMStatusInvalidParam;
    }
    MinimalACMContextSlot *ctx = find_context_by_bytes(reg, handle);
    if (!ctx) {
        return kMinimalACMStatusNotFound;
    }
    int32_t rc = context_set_data(ctx, 1u, pass, (uint32_t)passLen);
    if (rc == kMinimalACMStatusSuccess) {
        ctx->credTypesMask |= ((1u << 1) | (1u << 2));
        ctx->verifiedAtSec = nowSec;
    }
    return rc;
}

int32_t minimal_acm_context_attach_verified_passphrase(MinimalACMRegistry *reg,
                                                       const uint8_t handle[MINIMAL_ACM_HANDLE_SIZE],
                                                       const uint8_t *pass,
                                                       size_t passLen) {
    return minimal_acm_context_attach_verified_passphrase_ex(reg, handle, pass, passLen, 0u);
}
