/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * MinimalAppleACMRegistry.h — Pure C command auditor & context table skeleton
 * for MinimalAppleACM (zero XNU dependencies; unit-testable on Linux host).
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "MinimalAppleACMAbi.h"

#ifdef __cplusplus
extern "C" {
#endif

#define MINIMAL_ACM_MAX_AUDIT_ENTRIES 64u
#define MINIMAL_ACM_MAX_CONTEXTS      256u
#define MINIMAL_ACM_MAX_CTX_DATA      8u
#define MINIMAL_ACM_MAX_CTX_DATA_LEN  256u
#define MINIMAL_ACM_MAX_ENV_VARS      16u
#define MINIMAL_ACM_MAX_ENV_LEN       128u
#define MINIMAL_ACM_AUDIT_HEX_BYTES   24u
#define MINIMAL_ACM_CRED_TTL_SECONDS  300u /* 5-minute monotonic reuse TTL for verified passphrase */

typedef struct MinimalACMAuditEntry {
    uint8_t  command;
    uint32_t version;
    uint32_t lastInSize;
    uint32_t lastOutSize;
    uint32_t lastFlags;
    uint32_t hitCount;
    uint8_t  firstHex[MINIMAL_ACM_AUDIT_HEX_BYTES];
    uint8_t  firstHexLen;
    bool     used;
} MinimalACMAuditEntry;

typedef struct MinimalACMContextDataSlot {
    uint32_t dataType;
    uint32_t len;
    uint8_t  bytes[MINIMAL_ACM_MAX_CTX_DATA_LEN];
    bool     inUse;
} MinimalACMContextDataSlot;

typedef struct MinimalACMContextSlot {
    uint64_t                  handleId;
    uint8_t                   handleBytes[MINIMAL_ACM_HANDLE_SIZE];
    uint32_t                  ownerPid;
    uint32_t                  flags;
    uint32_t                  credTypesMask;
    uint64_t                  verifiedAtSec; /* monotonic uptime seconds when SEP attached verified cred */
    bool                      inUse;
    MinimalACMContextDataSlot data[MINIMAL_ACM_MAX_CTX_DATA];
} MinimalACMContextSlot;

typedef struct MinimalACMEnvSlot {
    uint32_t varId;
    uint32_t len;
    uint8_t  bytes[MINIMAL_ACM_MAX_ENV_LEN];
    bool     inUse;
} MinimalACMEnvSlot;

typedef struct MinimalACMRegistry {
    uint32_t              totalPerformCommands;
    uint32_t              totalDoubleClicks;
    uint32_t              totalLogLevelQueries;
    uint32_t              auditUniqueCount;
    uint32_t              auditTotalCount;
    uint64_t              loggingLevel;
    uint64_t              doubleClickCount;
    uint64_t              nextHandleId;
    MinimalACMAuditEntry  audit[MINIMAL_ACM_MAX_AUDIT_ENTRIES];
    MinimalACMContextSlot contexts[MINIMAL_ACM_MAX_CONTEXTS];
    MinimalACMEnvSlot     envVars[MINIMAL_ACM_MAX_ENV_VARS];
} MinimalACMRegistry;

void minimal_acm_registry_init(MinimalACMRegistry *reg);

/*
 * Handle selector 0 (extPerformCommand).
 * Validates minimum 8-byte header, records the command opcode in the audit table,
 * writes a conservative fail-closed response header if outBuf >= 8 bytes, and
 * sets *shouldLog / *hitCount for rate-limited kernel logging.
 *
 * Returns an ACM status code (e.g., kMinimalACMStatusNotSupported during
 * audit-only skeleton phase, or kMinimalACMStatusInvalidParam on bad buffers).
 */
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
                                                bool *isNewEntry);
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
                                             bool *isNewEntry);

/*
 * Format the in-memory audit table into a compact human-readable string
 * suitable for publishing in IORegistry (`MinimalACMAudit`) so audit data
 * survives dmesg ring-buffer rollover. Returns number of bytes written (excluding NUL).
 */
size_t minimal_acm_registry_format_audit(const MinimalACMRegistry *reg,
                                         char *buf,
                                         size_t bufSize);

/* Selector 1 (extDoubleClick): returns current double-click state/counter. */
uint64_t minimal_acm_registry_query_double_click(MinimalACMRegistry *reg);

/* Selector 2 (extGetLoggingLevel): returns current ACM logging level. */
uint64_t minimal_acm_registry_get_logging_level(MinimalACMRegistry *reg);

/*
 * In-memory context handle helpers (prepared for Step 3 once Mode 2 audit
 * confirms exact wire opcodes and payloads from coreauthd).
 */
uint64_t minimal_acm_context_create(MinimalACMRegistry *reg,
                                    uint32_t ownerPid,
                                    uint32_t flags);
bool minimal_acm_context_create_bytes(MinimalACMRegistry *reg,
                                      uint32_t ownerPid,
                                      uint32_t flags,
                                      uint8_t outHandle[MINIMAL_ACM_HANDLE_SIZE]);
bool minimal_acm_context_exists(const MinimalACMRegistry *reg, uint64_t handleId);
bool minimal_acm_context_exists_bytes(const MinimalACMRegistry *reg,
                                      const uint8_t handle[MINIMAL_ACM_HANDLE_SIZE]);
bool minimal_acm_context_delete(MinimalACMRegistry *reg, uint64_t handleId);
bool minimal_acm_context_delete_bytes(MinimalACMRegistry *reg,
                                      const uint8_t handle[MINIMAL_ACM_HANDLE_SIZE]);
uint32_t minimal_acm_context_active_count(const MinimalACMRegistry *reg);

/*
 * In-kernel companion bridge helpers (e.g. for MinimalAppleSEP / AppleKeyStore):
 *   - copy_passphrase: reads dataType=1 (passphrase) stored in the referenced
 *     16-byte ACM externalized context handle.
 *   - attach_verified_passphrase: stores a verified passphrase into dataType=1
 *     and marks credential bit 1 present on the referenced ACM context.
 */
int32_t minimal_acm_context_copy_passphrase(const MinimalACMRegistry *reg,
                                            const uint8_t handle[MINIMAL_ACM_HANDLE_SIZE],
                                            uint8_t *outPass,
                                            size_t outCap,
                                            size_t *outLen);
int32_t minimal_acm_context_attach_verified_passphrase_ex(MinimalACMRegistry *reg,
                                                          const uint8_t handle[MINIMAL_ACM_HANDLE_SIZE],
                                                          const uint8_t *pass,
                                                          size_t passLen,
                                                          uint64_t nowSec);
int32_t minimal_acm_context_attach_verified_passphrase(MinimalACMRegistry *reg,
                                                       const uint8_t handle[MINIMAL_ACM_HANDLE_SIZE],
                                                       const uint8_t *pass,
                                                       size_t passLen);

#ifdef __cplusplus
}
#endif
