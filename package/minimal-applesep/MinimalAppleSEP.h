/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * MinimalAppleSEP.h — Experimental opt-in ARM64 SEP / KeyStore vault companion
 * driver with pluggable platform-identity and QTEE/RPMB backends for UniXNU.
 *
 * Architecture:
 *   - Primary path: plugs into UniXNU's existing `AppleKeyStore` (`aks=1`,
 *     NativeKeyStoreEvents.cpp) via in-kernel C hooks so `MobileKeyBag` /
 *     `LocalAuthenticationRemoteService` keybag 3 verification is handled
 *     without registering a conflicting `AppleKeyStore` IOService.
 *   - Secondary path: optional root-only `MinimalAppleSEP` IOKit service for
 *     local diagnostics, audit, and vault bring-up.
 *
 * Gated behind boot-arg `sep`:
 *   0 (default) : disabled, zero IORegistry footprint (classes not registered)
 *   1           : register isolated node "MinimalAppleSEP" (bring-up)
 *   2           : audit-only mode (records MinimalSEPAudit, Fail-Closed)
 *   3           : active local keybag/vault mode (Fail-Closed on wrong secret)
 */
#pragma once

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Boot-time deferred probe entry (gated by boot-arg `sep`). */
void minimal_applesep_probe(void);

/*
 * Diagnostic stats array (counters clamped to INT32_MAX):
 *   [0] = state   (0=disabled, 1=started, <0=init error)
 *   [1] = mode    (boot-arg sep)
 *   [2] = backend (0=none, 1=software-ephemeral, 2=platform-identity, 3=qtee-rpmb)
 *   [3] = total opened user clients
 *   [4] = total external method calls
 *   [5] = total verify-secret attempts
 *   [6] = total verify-secret failures
 *   [7] = unique audited selectors
 */
extern volatile int32_t minimal_applesep_stats[8];

#ifdef __cplusplus
}
#endif
