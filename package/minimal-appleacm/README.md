# MinimalAppleACM

Minimal opt-in software `AppleCredentialManager` IOKit driver for UniXNU ARM64 platforms without Apple SEP hardware.

Used with boot-arg `acm=3` (strictly disabled by default when `acm=0` or omitted). Pairs with [MinimalAppleSEP](https://github.com/TongHuaQWQ/MinimalAppleSEP) for end-to-end encrypted credential verification (`LocalAuthentication` / `coreauthd` → `AppleKeyStore` → `MinimalAppleSEP`).

> 中文说明见 [README.zh-CN.md](README.zh-CN.md)。

---

## 1. Motivation

On non-Apple Silicon ARM64 platforms running macOS via UniXNU, Apple's stock `AppleCredentialManager.kext` cannot be prelinked because it depends on `AppleSEPManager` and `IOSlaveProcessor`. Without an `AppleCredentialManager` IOKit service, `coreauthd` continuously fails with:

```text
coreauthd: [com.apple.LocalAuthentication:ACM] ACMContextCreateWithFlags rc=-5.
```

As a result, GUI authorization sheets backed by `LocalAuthentication` (System Settings → Privacy & Security → "Allow applications from Anywhere", Passwords.app unlock, Gatekeeper overrides, and admin authentication prompts) cannot complete even though terminal `sudo` works via `opendirectoryd` ShadowHash.

`MinimalAppleACM` provides a self-contained, opt-in software implementation of the `AppleCredentialManagerUserClient` command surface required by `coreauthd`, `LocalAuthenticationCore`, and `authd`, plus an optional in-kernel companion bridge to [MinimalAppleSEP](https://github.com/TongHuaQWQ/MinimalAppleSEP).

---

## 2. Implemented Features & Companion Link with `MinimalAppleSEP`

- **Full minimal `AppleCredentialManagerUserClient` command set (`acm=3`)**:
  - Context lifecycle (`0x24`/`0x34`/`0x01`, `0x25`/`0x12` cross-process `CreateWithExternalForm`, `0x13` activate, `0x02` delete with secure wipe)
  - Per-context `8 × 256 B` data store (`0x28` `SetData` with `len=0` secure wipe, `0x29` two-stage `GetData` + `dataType`/`propertyId` split + `IOMemoryDescriptor`, dynamic 32 B `credentialEncodingSeed` for `dataType ∈ {13, 14}`)
  - Environment variable table (`0x19` `GetEnvVar` including `var=69` 26 B `ACMPoolInfo`, `0x2c` `SetEnvVar`)
  - Credential queries & removal (`0x04` `ContainsCredentialTypeEx`, `0x09` `RemoveCredentialsByType`)
- **Encrypted transport unwrap (`dataType=7` v2)**:
  - Pure-integer `HKDF-SHA256(salt=handle[16], ikm=seed_dt13[32], info="acm_transport")` + `AES-256-GCM` (16 B IV, empty AAD, 16 B tag) in `acm_decrypt_transport_v2()` (zero XNU deps, zero FP/NEON, verified against live macOS 27.3 `LocalAuthenticationCore` vectors with 1-bit tag tamper rejection).
- **Deep link with [MinimalAppleSEP](https://github.com/TongHuaQWQ/MinimalAppleSEP)**:
  - Exports in-kernel bridge hooks (`minimal_acm_is_ready_kernel`, `minimal_acm_copy_passphrase_kernel`, `minimal_acm_attach_verified_passphrase_kernel`) so `MinimalAppleSEP` can unwrap 16 B ACM handles passed via `AppleKeyStore` `sel=42 (kAKSVerifyPassword)` and mark verified contexts back in ACM without compile-time coupling.
- **Verified-credential policy reuse (`cmd=0x03`) with 300 s monotonic TTL**:
  - `VerifyPolicy` (`0x03`) remains strictly Fail-Closed (`satisfied=0`) for unverified contexts and for any biometrics-only (`TouchID`, `FaceID`, `DeviceOwnerAuthenticationWithBiometrics`) or `Watch`/`Companion` policy.
  - Only after `MinimalAppleSEP` verifies a passphrase and calls `minimal_acm_context_attach_verified_passphrase_ex()` does `cmd=0x03` return `satisfied=1, state=2` for passcode-capable policies.
  - Verified credentials carry a **300-second monotonic uptime TTL** (`MINIMAL_ACM_CRED_TTL_SECONDS = 300u`): expiry, `cmd=0x09` (`RemoveCredByType`), unverified `cmd=0x28` (`SetData` on `dt=1|7`), or `cmd=0x02` (`ContextDelete`) immediately clears `credTypesMask` and wipes the slot.

---

## 3. Security Boundary & Boot-Arg Gate

- **Not a hardware SEP**: Context handles, data slots, and transport seeds live in kernel RAM only; no hardware data protection, SecureToken, or biometric verification is claimed.
- **Boot-arg gate (`acm=0|1|2|3`)**:
  - `acm=0` (default): `MinimalAppleACMProbe.cpp` returns immediately without registering `OSMetaClass`; zero IORegistry footprint.
  - `acm=1`: Isolated node name `"MinimalAppleACM"` for bring-up testing.
  - `acm=2`: Publishes `"AppleCredentialManager"` in audit-only mode (`MinimalACMAudit` / `MinimalACMStats`); all commands return `kIOReturnUnsupported`.
  - `acm=3`: Active minimal command set + `MinimalAppleSEP` companion bridge; unimplemented commands remain Fail-Closed.

---

## 4. Supported ABI & Command Table (`26C5035r`)

| Selector | Method | Input | Output |
|---|---|---|---|
| `0` | `extPerformCommand` | variable struct / `IOMemoryDescriptor` (`>= 8 B`, `"DRCS"` header) | raw payload (no 8 B status prefix); errors via `IOReturn` |
| `1` | `extDoubleClick` | none | 1 scalar (`uint64_t`) |
| `2` | `extGetLoggingLevel` | none | 1 scalar (`uint64_t`) |

| Opcode | Command | Behavior (`acm=3`) |
|---|---|---|
| `0x16` (22) | Feature probe | Returns 1 zero byte |
| `0x24` / `0x34` / `0x01` | `ACMContextCreate*` | Allocates context (`16 B handle + 1 B flag + 4 B info`, legacy `17 B`) |
| `0x25` / `0x12` | `ACMContextCreateWithExternalForm` | Validates 16 B handle; returns `valid=1, flag=0, info=1` |
| `0x02` (2) | `ACMContextDelete` | Securely zeroes and frees context slot |
| `0x13` (19) | Context activate / check | Validates handle existence |
| `0x03` (3) | `ACMContextVerifyPolicyAndCopyRequirementEx` | Fail-Closed by default (`satisfied=0`); returns `satisfied=1, state=2` only for SEP-verified contexts within 300 s TTL on passcode-capable policies |
| `0x04` (4) | `ACMContextContainsCredentialTypeEx` | Enforces 300 s TTL and returns 4 B LE `0`/`1` from `credTypesMask` |
| `0x09` (9) | `ACMContextRemoveCredentialsByTypeAndScope` | Clears credential bit, resets `verifiedAtSec`, wipes `dataType=1` |
| `0x28` (40) | `ACMContextSetData` | Stores into `8 × 256 B` slots (`len=0` wipes slot); writing/clearing `dt=1|7` immediately drops prior verified bit |
| `0x29` (41) | `ACMContextGetData` / `GetDataProperty` | Two-stage `getSizeOnly` + `dataType`/`propertyId` split; synthesizes 32 B seed only for `prop==0 && type∈{13,14}` |
| `0x19` (25) | `ACMGetEnvironmentVariable` | `var=69` returns 26 B `ACMPoolInfo`; other vars from `16 × 128 B` table |
| `0x2c` (44) | `ACMSetEnvironmentVariable` | Stores variable in `16 × 128 B` table |

---

## 5. Build & Verification

### Host Unit Tests

```sh
cc -std=c11 -Wall -Wextra -Werror -O2 \
   -I. tests/minimal_acm_host_test.c MinimalAppleACMRegistry.c \
   -o /tmp/minimal_acm_host_test && /tmp/minimal_acm_host_test
```

Expected output:

```text
minimal_acm_host_test: ALL PASSED (sizeof(MinimalACMCommandHeader)=8)
```

### Hardware Verification Summary

Verified on Xiaomi Pad 7 (`uke`, SM7675) running UniXNU macOS 27.3 (`26C5035r`, `acm=3 sep=3`):
- `LAContext` cross-process round-trip & encrypted `dataType=7` v2 AES-256-GCM unwrap: 100% lossless recovery, zero `coreauthd` crashes.
- System Settings Gatekeeper authorization (`spctl --status` → `assessments disabled`) & Passwords.app unlock: wrong passwords rejected (`-536870194` via `MinimalAppleSEP`), valid password unlocks cleanly (`MinimalACMStats: cmds=288 unique=17 ctx=1 clients=15`).
- Monotonic 300 s TTL expiration & policy filtering verified in host tests and booted on hardware (`bt257`).
