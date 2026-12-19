/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * MinimalAppleACM.h — Experimental opt-in ARM64 AppleCredentialManager driver.
 *
 * Gated behind boot-arg `uke-minimal-acm` (or short alias `acm`):
 *   0 (default) : disabled, zero IORegistry footprint (class not registered)
 *   1           : register with isolated node name "MinimalAppleACM" (local test)
 *   2           : publish as "AppleCredentialManager" in audit-only mode
 *                 (records MinimalACMAudit, all commands Fail-Closed)
 *   3           : publish as "AppleCredentialManager" with verified minimal
 *                 protocol support (context lifecycle, policy, data, env pool)
 */
#pragma once

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Boot-time probe entry (mirrors MinimalAppleSMC / BatteryProbe pattern). */
void minimal_appleacm_probe(void);

/*
 * Optional in-kernel bridge for companion drivers (e.g. MinimalAppleSEP / AKS).
 * Safe to query even when acm=0..2 (returns 0 / not-supported).
 */
int32_t minimal_acm_is_ready_kernel(void);
int32_t minimal_acm_copy_passphrase_kernel(const uint8_t handle[16],
                                           uint8_t *outPass,
                                           size_t outCap,
                                           size_t *outLen);
int32_t minimal_acm_attach_verified_passphrase_kernel(const uint8_t handle[16],
                                                      const uint8_t *pass,
                                                      size_t passLen);

/*
 * Diagnostic stats array:
 *   [0] = state (0=disabled, 1=started, <0=init error)
 *   [1] = mode  (boot-arg uke-minimal-acm)
 *   [2] = total opened user clients
 *   [3] = total extPerformCommand calls (selector 0)
 *   [4] = total extDoubleClick calls    (selector 1)
 *   [5] = total extGetLoggingLevel      (selector 2)
 *   [6] = unique audited command opcodes
 *   [7] = reserved
 */
extern volatile int32_t minimal_appleacm_stats[8];

#ifdef __cplusplus
}
#endif
