/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * MinimalAppleSEP.cpp — Experimental opt-in ARM64 SEP / KeyStore vault companion
 * IOKit driver for UniXNU platforms (0.2.0-hardened).
 *
 * SAFETY & HARDENING:
 *   - Strictly disabled unless boot-arg `sep=1|2|3` is explicitly passed.
 *   - Does NOT register a conflicting `AppleKeyStore` IOService; integrates
 *     with UniXNU's existing `AppleKeyStore` (`aks=1`, NativeKeyStoreEvents.cpp)
 *     via in-kernel C hooks (`minimal_sep_verify_passcode_kernel` /
 *     `minimal_sep_query_keybag_state_kernel`).
 *   - UserClient mutators & secret checks require administrator privilege.
 *   - Heap-allocates MinimalSepRegistry via IOMalloc; zero-initializes pointers
 *     before allocation so free() is safe on partial init failure.
 *   - Publishes IORegistry audit properties strictly outside `fLock`.
 */
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/IOService.h>
#include <IOKit/IOUserClient.h>
#include <kern/clock.h>
#include <libkern/c++/OSDictionary.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/c++/OSString.h>
#include <pexpert/pexpert.h>
#include <sys/random.h>

#include "MinimalAppleSEP.h"
#include "MinimalAppleSEPAbi.h"
#include "MinimalAppleSEPBackend.h"
#include "MinimalAppleSEPRegistry.h"

static inline int32_t clamp_i32(uint64_t v) {
    return (v > 0x7fffffffULL) ? 0x7fffffff : static_cast<int32_t>(v);
}

static uint64_t sep_uptime_sec(void) {
    uint64_t abstime = 0u, ns = 0u;
    clock_get_uptime(&abstime);
    absolutetime_to_nanoseconds(abstime, &ns);
    return ns / 1000000000ULL;
}

class MinimalAppleSEP;

class MinimalAppleSEPUserClient : public IOUserClient {
    OSDeclareDefaultStructors(MinimalAppleSEPUserClient)

public:
    bool initWithTask(task_t owningTask, void *securityID, UInt32 type,
                      OSDictionary *properties) override;
    bool start(IOService *provider) override;
    void stop(IOService *provider) override;
    IOReturn clientClose(void) override;
    IOReturn externalMethod(uint32_t selector,
                            IOExternalMethodArguments *arguments,
                            IOExternalMethodDispatch *dispatch,
                            OSObject *target,
                            void *reference) override;

private:
    MinimalAppleSEP *fOwner;
    task_t           fTask;
    bool             fIsPrivileged;
};

class MinimalAppleSEP : public IOService {
    OSDeclareDefaultStructors(MinimalAppleSEP)

public:
    bool init(OSDictionary *dictionary = nullptr) override;
    bool start(IOService *provider) override;
    void stop(IOService *provider) override;
    void free(void) override;

    void setPublishMode(uint32_t mode) { fMode = mode; }
    IOReturn handleMethod(uint32_t selector,
                          bool isPrivileged,
                          const void *inBuf, size_t inSize,
                          void *outBuf, size_t *inOutSize);
    int32_t verifyPasscodeKernel(int32_t handle, const uint8_t *secret, size_t secretLen);
    int32_t verifyAksPasswordKernel(int32_t handle,
                                    uint32_t aksLockState,
                                    uint32_t isAcm,
                                    const uint8_t *rawIn,
                                    size_t rawLen);
    void    registerAcmBridgeKernel(const MinimalSepAcmBridgeOps *ops, void *ctx);
    int32_t queryKeybagStateKernel(int32_t handle, MinimalSepKeybagState *outState);
    void    recordAksAuditKernel(uint32_t aksSelector, int32_t aksRc);

private:
    void formatAuditLocked(char *statsBuf, size_t statsCap,
                           char *auditBuf, size_t auditCap,
                           const char **acmLinkOut);
    void publishAuditUnlocked(const char *statsBuf, const char *auditBuf,
                              const char *acmLink);

    IOLock             *fLock;
    MinimalSepRegistry *fRegistry;
    uint32_t            fMode;
    uint32_t            fAllowAcmLink;
};

OSDefineMetaClassAndStructors(MinimalAppleSEP, IOService)
OSDefineMetaClassAndStructors(MinimalAppleSEPUserClient, IOUserClient)

static MinimalAppleSEP *gMinimalSepInstance = nullptr;
static const MinimalSepAcmBridgeOps *gPendingAcmBridgeOps = nullptr;
static void *gPendingAcmBridgeCtx = nullptr;

/* ---------------- MinimalAppleSEP ---------------- */
bool MinimalAppleSEP::init(OSDictionary *dictionary) {
    fLock = nullptr;
    fRegistry = nullptr;
    fMode = 1u;
    fAllowAcmLink = 1u;
    if (!IOService::init(dictionary)) return false;

    fLock = IOLockAlloc();
    if (!fLock) return false;
    fRegistry = static_cast<MinimalSepRegistry *>(IOMalloc(sizeof(MinimalSepRegistry)));
    if (!fRegistry) {
        IOLockFree(fLock);
        fLock = nullptr;
        return false;
    }
    return true;
}

bool MinimalAppleSEP::start(IOService *provider) {
    if (!IOService::start(provider)) return false;

    /*
     * Backend selection priority (strictly honest capability reporting):
     *   1. Real QTEE SMC TA + RPMB (`minimal_sep_board_qtee_derive_key`)
     *   2. Immutable platform identity (`minimal_sep_board_platform_derive_key`)
     *   3. Ephemeral software backend (seeded with kernel CSPRNG)
     */
    const MinimalSepBackendOps *backend = minimal_sep_qtee_backend();
    int32_t rc = minimal_sep_registry_init(fRegistry, fMode, backend, nullptr);
    if (rc != kMinimalSepStatusSuccess) {
        backend = minimal_sep_platform_backend();
        rc = minimal_sep_registry_init(fRegistry, fMode, backend, nullptr);
    }
    if (rc != kMinimalSepStatusSuccess) {
        uint8_t swSeed[16];
        read_random(swSeed, sizeof(swSeed));
        backend = minimal_sep_software_backend();
        rc = minimal_sep_registry_init(fRegistry, fMode, backend, swSeed);
        volatile uint8_t *vp = swSeed;
        for (size_t i = 0; i < sizeof(swSeed); ++i) vp[i] = 0u;
        if (rc != kMinimalSepStatusSuccess) {
            minimal_applesep_stats[0] = -20;
            return false;
        }
    }

    minimal_applesep_stats[2] = static_cast<int32_t>(backend->kind);

    /* Optional boot-arg `sep-acm=0` forces standalone degraded mode; default 1 (auto-link). */
    unsigned sepAcm = 1u;
    if (PE_parse_boot_argn("sep-acm", &sepAcm, sizeof(sepAcm))) {
        fAllowAcmLink = sepAcm ? 1u : 0u;
    } else {
        fAllowAcmLink = 1u;
    }

    setName("MinimalAppleSEP");
    setProperty("IOUserClientClass", "MinimalAppleSEPUserClient");
    setProperty("MinimalSEPVersion", "0.2.0-hardened");
    setProperty("MinimalSEPMode", fMode, 32);
    setProperty("MinimalSEPBackend", backend->name);
    setProperty("MinimalSEPQteeDiag", minimal_sep_board_qtee_diag());
    setProperty("MinimalSEPAudit", "");

    char statsBuf[192];
    char auditBuf[512];
    const char *acmLink = "standalone";
    IOLockLock(fLock);
    minimal_sep_set_acm_bridge(fRegistry, gPendingAcmBridgeOps, gPendingAcmBridgeCtx, fAllowAcmLink);
    formatAuditLocked(statsBuf, sizeof(statsBuf), auditBuf, sizeof(auditBuf), &acmLink);
    IOLockUnlock(fLock);
    publishAuditUnlocked(statsBuf, auditBuf, acmLink);

    gMinimalSepInstance = this;
    registerService();
    minimal_applesep_stats[0] = 1;
    IOLog("MinimalSEP: started v0.2.0-hardened mode=%u backend=%s acm=%s\n",
          fMode, backend->name, acmLink);
    return true;
}

void MinimalAppleSEP::stop(IOService *provider) {
    if (gMinimalSepInstance == this) {
        gMinimalSepInstance = nullptr;
    }
    IOService::stop(provider);
}

void MinimalAppleSEP::free(void) {
    if (fRegistry) {
        minimal_sep_registry_destroy(fRegistry);
        IOFree(fRegistry, sizeof(MinimalSepRegistry));
        fRegistry = nullptr;
    }
    if (fLock) {
        IOLockFree(fLock);
        fLock = nullptr;
    }
    IOService::free();
}

void MinimalAppleSEP::formatAuditLocked(char *statsBuf, size_t statsCap,
                                        char *auditBuf, size_t auditCap,
                                        const char **acmLinkOut) {
    const MinimalSepAcmLinkMode linkMode = minimal_sep_get_acm_link_mode(fRegistry);
    const char *linkName = minimal_sep_acm_link_name(linkMode);
    if (acmLinkOut) *acmLinkOut = linkName;
    snprintf(statsBuf, statsCap,
             "calls=%llu unique=%u verify=%llu fail=%llu clients=%d backend=%d acm=%s acmhits=%llu/%llu/%llu",
             static_cast<unsigned long long>(fRegistry->totalCalls),
             fRegistry->auditCount,
             static_cast<unsigned long long>(fRegistry->verifyAttempts),
             static_cast<unsigned long long>(fRegistry->verifyFailures),
             static_cast<int>(minimal_applesep_stats[3]),
             static_cast<int>(minimal_applesep_stats[2]),
             linkName,
             static_cast<unsigned long long>(fRegistry->acmResolveHits),
             static_cast<unsigned long long>(fRegistry->acmAttachHits),
             static_cast<unsigned long long>(fRegistry->acmFallbackHits));
    minimal_sep_format_audit(fRegistry, auditBuf, auditCap);
}

void MinimalAppleSEP::publishAuditUnlocked(const char *statsBuf, const char *auditBuf,
                                           const char *acmLink) {
    setProperty("MinimalSEPStats", statsBuf);
    setProperty("MinimalSEPAudit", auditBuf);
    if (acmLink) {
        setProperty("MinimalSEPAcmLink", acmLink);
    }
}

IOReturn MinimalAppleSEP::handleMethod(uint32_t selector,
                                       bool isPrivileged,
                                       const void *inBuf, size_t inSize,
                                       void *outBuf, size_t *inOutSize) {
    if (!fLock || !fRegistry) return kIOReturnNotReady;

    const uint64_t nowSec = sep_uptime_sec();
    size_t outCap = inOutSize ? *inOutSize : 0u;
    size_t outLen = 0u;
    int32_t rc = kMinimalSepStatusUnsupported;

    /* Mutators and secret verification require administrator privilege. */
    if (selector >= kMinimalSepSelSetSecret && !isPrivileged) {
        rc = kMinimalSepStatusNotPriv;
        if (inOutSize) *inOutSize = 0u;
        char statsBuf[192], auditBuf[512];
        const char *acmLink = "standalone";
        IOLockLock(fLock);
        minimal_sep_audit_record(fRegistry, selector, inSize, 0u, rc);
        minimal_applesep_stats[4] = clamp_i32(fRegistry->totalCalls);
        minimal_applesep_stats[7] = clamp_i32(fRegistry->auditCount);
        formatAuditLocked(statsBuf, sizeof(statsBuf), auditBuf, sizeof(auditBuf), &acmLink);
        IOLockUnlock(fLock);
        publishAuditUnlocked(statsBuf, auditBuf, acmLink);
        return static_cast<IOReturn>(rc);
    }

    char statsBuf[192];
    char auditBuf[512];
    const char *acmLink = "standalone";
    IOLockLock(fLock);

    switch (selector) {
    case kMinimalSepSelGetCapabilities:
        if (outBuf && outCap >= sizeof(MinimalSepCapabilities)) {
            rc = minimal_sep_get_capabilities(fRegistry,
                     static_cast<MinimalSepCapabilities *>(outBuf));
            if (rc == kMinimalSepStatusSuccess) outLen = sizeof(MinimalSepCapabilities);
        } else {
            rc = kMinimalSepStatusInvalidParam;
        }
        break;
    case kMinimalSepSelGetKeybagState:
        if (inBuf && inSize >= sizeof(int32_t) && outBuf && outCap >= sizeof(MinimalSepKeybagState)) {
            int32_t handle = 0;
            memcpy(&handle, inBuf, sizeof(handle));
            rc = minimal_sep_get_keybag_state(fRegistry, handle, nowSec,
                     static_cast<MinimalSepKeybagState *>(outBuf));
            if (rc == kMinimalSepStatusSuccess) outLen = sizeof(MinimalSepKeybagState);
        } else {
            rc = kMinimalSepStatusInvalidParam;
        }
        break;
    case kMinimalSepSelSetSecret:
        if (inBuf && inSize == sizeof(MinimalSepSecretReq)) {
            rc = minimal_sep_set_secret(fRegistry,
                     static_cast<const MinimalSepSecretReq *>(inBuf), nowSec);
        } else {
            rc = kMinimalSepStatusInvalidParam;
        }
        break;
    case kMinimalSepSelVerifySecret:
        if (inBuf && inSize == sizeof(MinimalSepSecretReq) &&
            outBuf && outCap >= sizeof(MinimalSepVerifyResp)) {
            const auto *sreq = static_cast<const MinimalSepSecretReq *>(inBuf);
            auto *vresp = static_cast<MinimalSepVerifyResp *>(outBuf);
            if (sreq->secretLen == 0u || sreq->secretLen > MINIMAL_SEP_MAX_SECRET_LEN) {
                rc = kMinimalSepStatusInvalidParam;
            } else {
                MinimalSepVerifierSnapshot snap;
                rc = minimal_sep_snapshot_verifier(fRegistry, sreq->handle, nowSec, &snap, vresp);
                if (rc == kMinimalSepStatusSuccess) {
                    /* Evaluate PBKDF2/HMAC strictly outside fLock. */
                    IOLockUnlock(fLock);
                    int matched = minimal_sep_eval_verifier(&snap, sreq->secret, sreq->secretLen);
                    minimal_sep_wipe_verifier_snapshot(&snap);
                    IOLockLock(fLock);
                    rc = minimal_sep_finish_verify(fRegistry, sreq->handle, sep_uptime_sec(),
                                                   matched, vresp);
                } else {
                    minimal_sep_wipe_verifier_snapshot(&snap);
                }
            }
            if (rc == kMinimalSepStatusSuccess ||
                rc == kMinimalSepStatusBadSecret ||
                rc == kMinimalSepStatusLocked) {
                outLen = sizeof(MinimalSepVerifyResp);
            }
        } else {
            rc = kMinimalSepStatusInvalidParam;
        }
        break;
    case kMinimalSepSelSetPbkdf2Verifier:
        if (inBuf && inSize == sizeof(MinimalSepPbkdf2VerifierReq)) {
            rc = minimal_sep_set_pbkdf2_verifier(
                     fRegistry,
                     static_cast<const MinimalSepPbkdf2VerifierReq *>(inBuf));
        } else {
            rc = kMinimalSepStatusInvalidParam;
        }
        break;
    case kMinimalSepSelLockKeybag:
        if (inBuf && inSize >= sizeof(int32_t)) {
            int32_t handle = 0;
            memcpy(&handle, inBuf, sizeof(handle));
            rc = minimal_sep_lock_keybag(fRegistry, handle);
        } else {
            rc = kMinimalSepStatusInvalidParam;
        }
        break;
    case kMinimalSepSelSealBlob:
        if (inBuf && inSize >= 8u && inSize <= sizeof(MinimalSepBlobReq)) {
            const auto *breq = static_cast<const MinimalSepBlobReq *>(inBuf);
            if (breq->dataLen <= inSize - 8u) {
                uint8_t ent[MINIMAL_SEP_NONCE_LEN];
                read_random(ent, sizeof(ent));
                rc = minimal_sep_seal_blob(fRegistry, breq->handle, ent,
                         breq->data, breq->dataLen,
                         static_cast<uint8_t *>(outBuf), outCap, &outLen);
                volatile uint8_t *vp = ent;
                for (size_t i = 0; i < sizeof(ent); ++i) vp[i] = 0u;
            } else {
                rc = kMinimalSepStatusInvalidParam;
            }
        } else {
            rc = kMinimalSepStatusInvalidParam;
        }
        break;
    case kMinimalSepSelUnsealBlob:
        if (inBuf && inSize >= 8u && inSize <= sizeof(MinimalSepBlobReq)) {
            const auto *breq = static_cast<const MinimalSepBlobReq *>(inBuf);
            if (breq->dataLen <= inSize - 8u) {
                rc = minimal_sep_unseal_blob(fRegistry, breq->handle,
                         breq->data, breq->dataLen,
                         static_cast<uint8_t *>(outBuf), outCap, &outLen);
            } else {
                rc = kMinimalSepStatusInvalidParam;
            }
        } else {
            rc = kMinimalSepStatusInvalidParam;
        }
        break;
    default:
        rc = kMinimalSepStatusUnsupported;
        break;
    }

    if (inOutSize) *inOutSize = outLen;
    minimal_sep_audit_record(fRegistry, selector, inSize, outLen, rc);
    minimal_applesep_stats[4] = clamp_i32(fRegistry->totalCalls);
    minimal_applesep_stats[5] = clamp_i32(fRegistry->verifyAttempts);
    minimal_applesep_stats[6] = clamp_i32(fRegistry->verifyFailures);
    minimal_applesep_stats[7] = clamp_i32(fRegistry->auditCount);
    formatAuditLocked(statsBuf, sizeof(statsBuf), auditBuf, sizeof(auditBuf), &acmLink);

    IOLockUnlock(fLock);
    publishAuditUnlocked(statsBuf, auditBuf, acmLink);
    return static_cast<IOReturn>(rc);
}

int32_t MinimalAppleSEP::verifyPasscodeKernel(int32_t handle,
                                              const uint8_t *secret,
                                              size_t secretLen) {
    if (!fLock || !fRegistry || !secret || secretLen == 0u || secretLen > MINIMAL_SEP_MAX_SECRET_LEN) {
        return kMinimalSepStatusInvalidParam;
    }
    MinimalSepSecretReq req;
    memset(&req, 0, sizeof(req));
    req.handle = handle;
    req.secretLen = static_cast<uint32_t>(secretLen);
    memcpy(req.secret, secret, secretLen);

    MinimalSepVerifyResp resp;
    const uint64_t nowSec = sep_uptime_sec();
    IOLockLock(fLock);
    int32_t rc = minimal_sep_verify_secret(fRegistry, &req, nowSec, &resp);
    IOLockUnlock(fLock);

    volatile uint8_t *p = reinterpret_cast<volatile uint8_t *>(&req);
    for (size_t i = 0; i < sizeof(req); ++i) p[i] = 0u;
    return rc;
}

int32_t MinimalAppleSEP::queryKeybagStateKernel(int32_t handle, MinimalSepKeybagState *outState) {
    if (!fLock || !fRegistry || !outState) return kMinimalSepStatusInvalidParam;
    const uint64_t nowSec = sep_uptime_sec();
    IOLockLock(fLock);
    int32_t rc = minimal_sep_get_keybag_state(fRegistry, handle, nowSec, outState);
    IOLockUnlock(fLock);
    return rc;
}

void MinimalAppleSEP::registerAcmBridgeKernel(const MinimalSepAcmBridgeOps *ops, void *ctx) {
    if (!fLock || !fRegistry) return;
    char statsBuf[192];
    char auditBuf[512];
    const char *acmLink = "standalone";
    IOLockLock(fLock);
    minimal_sep_set_acm_bridge(fRegistry, ops, ctx, fAllowAcmLink);
    formatAuditLocked(statsBuf, sizeof(statsBuf), auditBuf, sizeof(auditBuf), &acmLink);
    IOLockUnlock(fLock);
    publishAuditUnlocked(statsBuf, auditBuf, acmLink);
}

int32_t MinimalAppleSEP::verifyAksPasswordKernel(int32_t handle,
                                                 uint32_t aksLockState,
                                                 uint32_t isAcm,
                                                 const uint8_t *rawIn,
                                                 size_t rawLen) {
    if (!fLock || !fRegistry) return kMinimalSepStatusUnsupported;

    /* Snapshot bridge pointers under fLock, then release BEFORE calling ACM (acyclic lock order). */
    IOLockLock(fLock);
    const MinimalSepAcmBridgeOps *acmOps = fRegistry->acmBridge;
    void *acmCtx = fRegistry->acmBridgeCtx;
    const uint32_t allowLink = fRegistry->acmLinkPolicy;
    IOLockUnlock(fLock);

    MinimalSepAksPrepared prep;
    int32_t prc = minimal_sep_prepare_aks_secret(acmOps, acmCtx, allowLink,
                                                 isAcm, rawIn, rawLen, &prep);
    if (prc != kMinimalSepStatusSuccess) {
        minimal_sep_wipe_aks_prepared(&prep);
        return prc;
    }

    const uint64_t nowSec = sep_uptime_sec();
    uint8_t shouldAttach = 0u;
    char statsBuf[192];
    char auditBuf[512];
    const char *acmLink = "standalone";

    int32_t normHandle = (handle == -3) ? kMinimalSepKeybagSession : handle;
    MinimalSepVerifierSnapshot snap;
    memset(&snap, 0, sizeof(snap));
    bool needEvalOutsideLock = false;
    int32_t vrc = kMinimalSepStatusUnsupported;

    IOLockLock(fLock);
    if (fRegistry->rootKeyReady && fRegistry->mode >= 3u &&
        normHandle >= 0 && (uint32_t)normHandle < MINIMAL_SEP_MAX_KEYBAGS &&
        fRegistry->keybags[(uint32_t)normHandle].configured &&
        !(prep.isAcm && !prep.acmResolved) && prep.secretLen > 0u) {
        if (prep.isAcm && prep.acmResolved) {
            fRegistry->acmResolveHits++;
        } else if (prep.isAcm && prep.usedFallback) {
            fRegistry->acmFallbackHits++;
        }
        vrc = minimal_sep_snapshot_verifier(fRegistry, normHandle, nowSec, &snap, nullptr);
        if (vrc == kMinimalSepStatusSuccess) {
            needEvalOutsideLock = true;
        }
    } else {
        vrc = minimal_sep_commit_aks_verify(fRegistry, handle, aksLockState,
                                            &prep, nowSec, &shouldAttach);
    }
    IOLockUnlock(fLock);

    if (needEvalOutsideLock) {
        int matched = minimal_sep_eval_verifier(&snap, prep.secret, prep.secretLen);
        minimal_sep_wipe_verifier_snapshot(&snap);
        IOLockLock(fLock);
        vrc = minimal_sep_finish_verify(fRegistry, normHandle, sep_uptime_sec(), matched, nullptr);
        if (vrc == kMinimalSepStatusSuccess &&
            prep.linkMode == kMinimalSepAcmLinkLinked &&
            prep.hasAttachHandle && prep.secretLen > 0u) {
            shouldAttach = 1u;
        }
        minimal_sep_audit_record(fRegistry, 0x1000u + 42u, rawLen, 0u, vrc);
        minimal_applesep_stats[4] = clamp_i32(fRegistry->totalCalls);
        minimal_applesep_stats[5] = clamp_i32(fRegistry->verifyAttempts);
        minimal_applesep_stats[6] = clamp_i32(fRegistry->verifyFailures);
        minimal_applesep_stats[7] = clamp_i32(fRegistry->auditCount);
        formatAuditLocked(statsBuf, sizeof(statsBuf), auditBuf, sizeof(auditBuf), &acmLink);
        IOLockUnlock(fLock);
    } else {
        minimal_sep_wipe_verifier_snapshot(&snap);
        IOLockLock(fLock);
        minimal_sep_audit_record(fRegistry, 0x1000u + 42u, rawLen, 0u, vrc);
        minimal_applesep_stats[4] = clamp_i32(fRegistry->totalCalls);
        minimal_applesep_stats[5] = clamp_i32(fRegistry->verifyAttempts);
        minimal_applesep_stats[6] = clamp_i32(fRegistry->verifyFailures);
        minimal_applesep_stats[7] = clamp_i32(fRegistry->auditCount);
        formatAuditLocked(statsBuf, sizeof(statsBuf), auditBuf, sizeof(auditBuf), &acmLink);
        IOLockUnlock(fLock);
    }

    if (vrc == kMinimalSepStatusSuccess && shouldAttach) {
        if (minimal_sep_finish_aks_attach(acmOps, acmCtx, &prep) == 0) {
            IOLockLock(fLock);
            fRegistry->acmAttachHits++;
            formatAuditLocked(statsBuf, sizeof(statsBuf), auditBuf, sizeof(auditBuf), &acmLink);
            IOLockUnlock(fLock);
        }
    }

    minimal_sep_wipe_aks_prepared(&prep);
    publishAuditUnlocked(statsBuf, auditBuf, acmLink);
    return vrc;
}

void MinimalAppleSEP::recordAksAuditKernel(uint32_t aksSelector, int32_t aksRc) {
    if (!fLock || !fRegistry) return;
    char statsBuf[192];
    char auditBuf[512];
    const char *acmLink = "standalone";
    IOLockLock(fLock);
    minimal_sep_audit_record(fRegistry, 0x1000u + aksSelector, 0u, 0u, aksRc);
    minimal_applesep_stats[4] = clamp_i32(fRegistry->totalCalls);
    minimal_applesep_stats[7] = clamp_i32(fRegistry->auditCount);
    formatAuditLocked(statsBuf, sizeof(statsBuf), auditBuf, sizeof(auditBuf), &acmLink);
    IOLockUnlock(fLock);
    publishAuditUnlocked(statsBuf, auditBuf, acmLink);
}

/* ---------------- MinimalAppleSEPUserClient ---------------- */
bool MinimalAppleSEPUserClient::initWithTask(task_t owningTask, void *securityID,
                                             UInt32 type, OSDictionary *properties) {
    fOwner = nullptr;
    fTask = nullptr;
    fIsPrivileged = false;
    if (!IOUserClient::initWithTask(owningTask, securityID, type, properties)) return false;
    fTask = owningTask;
    fIsPrivileged = (clientHasPrivilege(owningTask, kIOClientPrivilegeAdministrator) == kIOReturnSuccess);
    return true;
}

bool MinimalAppleSEPUserClient::start(IOService *provider) {
    fOwner = OSDynamicCast(MinimalAppleSEP, provider);
    if (!fOwner || !IOUserClient::start(provider)) {
        fOwner = nullptr;
        return false;
    }
    minimal_applesep_stats[3] = minimal_applesep_stats[3] + 1;
    return true;
}

void MinimalAppleSEPUserClient::stop(IOService *provider) {
    fOwner = nullptr;
    IOUserClient::stop(provider);
}

IOReturn MinimalAppleSEPUserClient::clientClose(void) {
    terminate();
    return kIOReturnSuccess;
}

IOReturn MinimalAppleSEPUserClient::externalMethod(uint32_t selector,
                                                   IOExternalMethodArguments *arguments,
                                                   IOExternalMethodDispatch *dispatch,
                                                   OSObject *target,
                                                   void *reference) {
    (void)dispatch; (void)target; (void)reference;
    if (!fOwner || !arguments) return kIOReturnNotReady;

    size_t outSize = arguments->structureOutputSize;
    IOReturn kr = fOwner->handleMethod(selector,
                                       fIsPrivileged,
                                       arguments->structureInput,
                                       arguments->structureInputSize,
                                       arguments->structureOutput,
                                       &outSize);
    arguments->structureOutputSize = static_cast<uint32_t>(outSize);
    return kr;
}

/* ---------------- C Bridges & Probe Start ---------------- */
extern "C" void minimal_sep_register_acm_bridge_kernel(const MinimalSepAcmBridgeOps *ops, void *ctx) {
    gPendingAcmBridgeOps = ops;
    gPendingAcmBridgeCtx = ctx;
    if (gMinimalSepInstance) {
        gMinimalSepInstance->registerAcmBridgeKernel(ops, ctx);
    }
}

extern "C" int32_t minimal_sep_verify_aks_password_kernel(int32_t handle,
                                                          uint32_t aksLockState,
                                                          uint32_t isAcm,
                                                          const uint8_t *rawIn,
                                                          size_t rawLen) {
    if (!gMinimalSepInstance) return kMinimalSepStatusUnsupported;
    return gMinimalSepInstance->verifyAksPasswordKernel(handle, aksLockState, isAcm, rawIn, rawLen);
}

extern "C" int32_t minimal_sep_verify_passcode_kernel(int32_t handle,
                                                      const uint8_t *secret,
                                                      size_t secretLen) {
    if (!gMinimalSepInstance) return kMinimalSepStatusUnsupported;
    return gMinimalSepInstance->verifyPasscodeKernel(handle, secret, secretLen);
}

extern "C" int32_t minimal_sep_query_keybag_state_kernel(int32_t handle,
                                                         MinimalSepKeybagState *outState) {
    if (!gMinimalSepInstance) return kMinimalSepStatusUnsupported;
    return gMinimalSepInstance->queryKeybagStateKernel(handle, outState);
}

extern "C" void minimal_sep_aks_audit_kernel(uint32_t aksSelector, int32_t aksRc) {
    if (!gMinimalSepInstance) return;
    gMinimalSepInstance->recordAksAuditKernel(aksSelector, aksRc);
}

extern "C" void minimal_applesep_start(unsigned mode) {
    IOPlatformExpert *pe = IOService::getPlatform();
    if (!pe) {
        minimal_applesep_stats[0] = -12;
        return;
    }
    MinimalAppleSEP *svc = OSTypeAlloc(MinimalAppleSEP);
    if (!svc) {
        minimal_applesep_stats[0] = -13;
        return;
    }
    if (!svc->init()) {
        svc->release();
        minimal_applesep_stats[0] = -14;
        return;
    }
    svc->setPublishMode(mode);
    if (!svc->attach(pe)) {
        svc->release();
        minimal_applesep_stats[0] = -15;
        return;
    }
    if (!svc->start(pe)) {
        svc->detach(pe);
        svc->release();
        minimal_applesep_stats[0] = -16;
        return;
    }
}
