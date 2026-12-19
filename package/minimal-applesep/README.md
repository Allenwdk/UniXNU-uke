# MinimalAppleSEP (`0.2.0-hardened`)

Experimental opt-in ARM64 SEP / KeyStore vault companion driver for UniXNU platforms without Apple SEP hardware. Plugs into UniXNU's existing `AppleKeyStore` (`aks=1`, `NativeKeyStoreEvents.cpp`) and pairs with [MinimalAppleACM](https://github.com/TongHuaQWQ/MinimalAppleACM) for end-to-end encrypted local authentication.

> 中文说明见 [README.zh-CN.md](README.zh-CN.md)。

---

## 1. Architecture & Relationship with `MinimalAppleACM`

- **Component name**: `MinimalAppleSEP` (part of the `MinimalAppleACM` / `MinimalAppleSEP` / `MinimalAppleSMC` family).
- **Zero conflict with UniXNU's `AppleKeyStore`**:
  - `MobileKeyBag`, `LocalAuthentication`, and `coreauthd` talk exclusively to UniXNU's existing `AppleKeyStore` (`aks=1`).
  - `MinimalAppleSEP` does **not** register a duplicate `AppleKeyStore` service; instead it exports in-kernel C bridges (`minimal_sep_verify_aks_password_kernel`, `minimal_sep_verify_passcode_kernel`, `minimal_sep_query_keybag_state_kernel`, `minimal_sep_aks_audit_kernel`) consumed by `NativeKeyStoreEvents.cpp` / `KeyStoreProbe.cpp`.
- **Deep link with [MinimalAppleACM](https://github.com/TongHuaQWQ/MinimalAppleACM) (with automatic degradation)**:
  - `MinimalAppleSEP` and `MinimalAppleACM` are independently deployable with zero compile-time coupling.
  - When both `acm=3` and `sep=3` are active, `KeyStoreProbe` registers `MinimalSepAcmBridgeOps` at runtime (`MinimalSEPAcmLink = "linked"`):
    1. `AppleKeyStore sel=42 (kAKSVerifyPassword)` passes the 16 B ACM externalized handle (`UKEACM\x01\x00` magic, supporting `s0`/`s1` dual-handle fallback) to `MinimalAppleSEP`.
    2. `MinimalAppleSEP` calls `MinimalAppleACM` strictly **outside** `fLock` (acyclic lock order `AKS → ACM → SEP`) to unwrap the `AES-256-GCM` (`dataType=7`) credential.
    3. `MinimalAppleSEP` evaluates the `PBKDF2-HMAC-SHA512` / `HMAC-SHA256` verifier outside `fLock`, updates lockout counters, and on success calls `attachVerifiedPassphrase` back into `MinimalAppleACM` to arm 300 s verified policy reuse (`cmd=0x03`).
  - If `MinimalAppleACM` is absent or `sep-acm=0` is set, `MinimalAppleSEP` automatically degrades to `standalone` / `degraded` mode without crashing.

---

## 2. Implemented Features

- **Boot-arg gate (`sep=0|1|2|3`)**:
  - `sep=0` (default): zero `OSMetaClass` registration and zero IORegistry footprint.
  - `sep=1`: isolated `MinimalAppleSEP` bring-up node.
  - `sep=2`: audit-only mode (`MinimalSEPAudit` deduplicated by selector; all mutators/verifiers Fail-Closed).
  - `sep=3`: active local keybag/vault + `AppleKeyStore` (`sel=42`, `sel=17/35/142`) + `MinimalAppleACM` bridge.
- **Zero-hardcode, zero-plaintext `PBKDF2-HMAC-SHA512` verifier**:
  - Pure-integer SHA-512 / HMAC-SHA512 / PBKDF2-HMAC-SHA512 (zero XNU deps, zero FP/NEON).
  - Root-only `kMinimalSepSelSetPbkdf2Verifier (sel=7)` accepts OpenDirectory `SALTED-SHA512-PBKDF2` salt + hash + iteration count (idempotent re-entry & live password rotation when the user changes their macOS login password).
  - Lock-split verification (`minimal_sep_snapshot_verifier` → `minimal_sep_eval_verifier` outside `fLock` → `minimal_sep_finish_verify`), keeping ~39.5 ms PBKDF2 evaluation off the driver lock.
- **Live `AppleKeyStore` lockout & failed-attempt passthrough (`sel=17/35/142`)**:
  - 5-attempt / 60-second monotonic lockout enforced symmetrically across `VerifySecret` and `SetSecret` rotation; any failure immediately clears `unlocked = 0`.
  - `minimal_sep_query_keybag_state_kernel()` feeds live `"sfa"` (failed attempts) and `"sb"` (backoff seconds) into `AppleKeyStore` `aks_get_device_state` / `aks_get_extended_device_state` / `aks_internal_state`.
- **Three honest pluggable root-key backends (`MinimalAppleSEPBackend.h`)**:
  1. `qtee-rpmb` (`backend=3`, `caps=0x3c`): Implemented for SM7675 `uke` in `uke/MinimalAppleSEPUkeBridge.cpp` (`-DMINIMAL_SEP_HAVE_QTEE_BRIDGE=1`). Performs a **100% read-only, non-destructive** 4-stage hardware attestation: `/chosen/unique-chip-id`, live Qualcomm QTEE SMC SHM bridge check (`sm7675_scm_call(0x0c, 0x1c)`), real UFS Device/Geometry/RPMB Unit/Serial descriptors (`native_ufs_query_desc`), and real JEDEC UFS RPMB `READ_WRITE_COUNTER (0x0002)` on Well-Known LUN `0xC4` (`native_ufs_rpmb_scsi`, verifying `rspType=0x0200`, `rspRes=0x0000`, nonce echo, and non-zero 32 B hardware HMAC-SHA256 at offset `196..227` — **zero writes** to OEM RPMB sectors). Publishes `MinimalSEPQteeDiag` and fails closed to `backend=2` if any hardware check fails.
  2. `platform-identity` (`backend=2`, `caps=0x32`): Deterministic board-identity KDF bound to `/chosen/unique-chip-id` (`-DMINIMAL_SEP_HAVE_PLATFORM_BRIDGE=1`); fails closed if absent.
  3. `software-ephemeral` (`backend=1`, `caps=0x31`): Kernel CSPRNG-seeded software root for host tests & bring-up (never claims QTEE/RPMB capabilities).
- **Nonce-randomized, handle-bound AEAD sealing (`MSE2`)**: 60-byte header (`"MSE2"` + `handle` + `plainLen` + 16 B nonce + 32 B HMAC-SHA256 tag).

---

## 3. Security Boundary (Explicit)

| Capability | Status | Notes |
|---|---|---|
| Local passcode verification (`MobileKeyBag` keybag 3 via `AppleKeyStore` `sel=42`) | ✅ Verified on hardware | Pure-integer `PBKDF2-HMAC-SHA512` synced from OpenDirectory; zero hardcoded secrets |
| Live failed-attempt & backoff reporting (`AppleKeyStore` `sel=17/35/142`) | ✅ Verified on hardware | `aks_get_extended_device_state(0)` reports live `sfa` / `sb` |
| `QTEE + UFS RPMB` read-only hardware attestation (`backend=3`) | ✅ Verified on hardware | SM7675 `uke`: `MinimalSEPQteeDiag = "ok dev=64B unit=35B serial=26B rel_wr=64 rpmb_wc=12145"` |
| Local vault blob sealing (`MSE2`) & `MinimalAppleACM` deep link | ✅ Verified on hardware | Constant-time HMAC-SHA256 + `AES-256-GCM` unwrap + 300 s ACM TTL |
| FairPlay (`hi32` / `cryptid=1`), Apple BAA certs, iCloud ADP | ❌ Out of scope | Requires Apple factory-fused SEP UID/GID keys & Apple CA hardware certs |

---

## 4. Host Unit Tests

```sh
cc -Wall -Wextra -Werror -O2 \
   -I. MinimalAppleSEPRegistry.c tests/minimal_sep_host_test.c \
   -o /tmp/minimal_sep_test && /tmp/minimal_sep_test
```

All 9 host regression tests pass (`test_qtee_and_platform_fail_closed_without_hooks`, `test_audit_only_mode_fail_closed`, `test_keybag3_lockout_rotation_and_expiry`, `test_nonce_bound_blob_seal_unseal`, `test_audit_selector_dedup`, `test_acm_deep_link_and_attach`, `test_acm_auto_degradation_and_standalone`, `test_pbkdf2_sha512_od_verifier_and_rotation`, `test_aks_16b_16b_acm_magic_dispatch`).
