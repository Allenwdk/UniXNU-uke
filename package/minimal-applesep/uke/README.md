# MinimalAppleSEP — `uke` (SM7675) Board Bridge Integration Notes

This directory holds `uke`-specific integration files for `MinimalAppleSEP` (`0.2.0-hardened`), keeping the core component hardware-agnostic and keeping `work/push/uke-main-merge` untouched during concurrent window work.

## Files

- `MinimalAppleSEPUkeBridge.cpp`: Strong definition of `minimal_sep_board_platform_derive_key()` bound strictly to BOTH `IOPlatformUUID` and `/chosen/unique-chip-id` (Fail-Closed if either is absent). Does **not** claim `QteeTransport` or `UfsRpmb` until a real QTEE TA key-derivation handler is wired.

## Next Bring-Up Steps on `uke`

1. Wire `MinimalAppleSEP` (`MinimalAppleSEP.cpp`, `MinimalAppleSEPProbe.cpp`, `MinimalAppleSEPRegistry.c`, and `uke/MinimalAppleSEPUkeBridge.cpp`) into the build list and invoke `minimal_applesep_probe()` during late platform bring-up (gated by boot-arg `sep=0|1|2|3`, default `0`; `MinimalAppleSEPProbe.cpp` automatically resolves `uke_kext_class_begin/end`).
2. Use UniXNU's existing `AppleKeyStore` (`aks=1`, `KeyStoreProbe.cpp` 96-selector counter + `NativeKeyStoreEvents.cpp`) to capture the exact selector and payload sent by `LocalAuthenticationRemoteService` / `MobileKeyBag` for `keybag 3`.
3. Route that selector in `NativeKeyStoreEvents.cpp` to `minimal_sep_verify_passcode_kernel()` / `minimal_sep_query_keybag_state_kernel()`.
