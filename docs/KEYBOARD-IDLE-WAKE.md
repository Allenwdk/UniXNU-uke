# Keyboard cover idle wake

| Path | Behavior |
| --- | --- |
| Awake input | An attached, enabled cover receives the upstream 12-second keyboard power vote. The vote has an independent deadline and does not rewrite backlight levels. |
| Accessory wake | The first awake report invalidates the controller-side touchpad and LED caches. The worker reapplies requested state once. Duplicate awake reports do not retrigger it. |
| Cover state | Detach cancels power requests. Hall disable suppresses them; re-enabling input schedules an immediate vote. System sleep pauses the worker. |
| Retry | Empty idle FIFO reads and output failures retain their separate retries. Only three IRQ-backed read failures start controller recovery. |

On Uke/iPadOS 27.0.1 24A446, the owner reproduced no motion before Shift and normal motion after Shift. The matching firmware reply was awake; no detach or controller recovery occurred in that window. Host protocol/service/HID tests and the production wake-handler test pass. On the repair image 2843827fd3d9, the owner confirms idle motion wake works after one initial physical press. First-use activation after boot remains unresolved; the matched boot is 213518D1-30A4-4911-9034-741E6180D976.

Run `scripts/check-keyboard-cover-host.py` and `scripts/check-keyboard-wake-host.py`; the service and WN8030 protocol harnesses are in `package/tests/`.

## Uke awake pin

GPIO98 is raw high for awake and low for sleep. OEM `Nanosic_PM_try_wakeup` passes 1 to `Nanosic_GPIO_sleep`, whose setter writes that value through `gpiod_set_raw_value`; `Nanosic_PM_sleep` passes 0. The Linux board overlay expresses this as active-low `sleep-gpios`. Setup and reset begin asleep, reset exits high, system suspend goes low, and system resume goes high before its wake delay. `check-keyboard-power-host.py` runs the production reset and power-change functions against this physical-level contract. On f2d0f6c9f81d, the owner confirms first-use trackpad motion and keyboard backlight are repaired.

## Recovery policy

Successful empty FIFO reads consume stale edge announcements without resetting firmware. Only failed I2C transfers count toward recovery. The earlier level-drain candidate treated emptiness as failure and reloaded firmware repeatedly (bus=0, about 5.38 seconds per reload); that regression was removed.

## Uke IRQ occupancy correction

Matched passive samples show raw GPIO116 high with a valid sync header and zero payload, during both working and idle intervals. Treat only captured rising edges as report notifications; do not infer FIFO occupancy from the raw level. Active drain consumes the announced edge snapshot, empty successful reads are nonfatal, and background polling remains every 12 seconds. This restores the upstream edge-triggered form and removes the approximately 9.3 Hz empty-read loop introduced by level draining. Idle-freeze and automatic backlight dimming require hardware qualification of this correction.

## Current hardware failure and protocol capture

The edge-read image 88c498e62baf still loses both keyboard and touchpad input after idle. Boot 6A7E0808-E72C-4C51-B6A0-7B9C5470AB9B freezes its input counters at keyboard=2 and touchpad=446, with zero HID errors while vendor replies continue. Closing/opening for 30 seconds changes the reported accessory sleep state and confirms backlight 0/100, but does not restore input. Disconnecting USB and closing for a minute produces a real 45806 ms system suspend/resume; the owner still reports no input, and input counters remain unchanged after resume.

The next candidate adds passive, bounded protocol metadata under existing kbd-diag=1: authentication request/init/challenge counts, sanitized request reason, all vendor type/route/command/size counts, MCU electrical attachment status, command-result codes and unknown parser boundaries. It records no key usages, contacts or authentication payload. Runtime policy, control commands and recovery remain as in 88c498e62baf. This candidate diagnoses the remaining failure; extended idle input and automatic backlight off are open.

See the workspace evidence directory uke-artifacts/evidence/2026-12-01-keyboard-edge-repro. Run package/tests/keyboard_telemetry_host.cpp with Wn8030.c under ASan/UBSan, plus check-keyboard-fifo-host.py and check-keyboard-diagnostic-host.py.

## Authentication candidate

| Layer | Implementation and evidence |
| --- | --- |
| Sheng reference | c8f92b208068eeaa4cd2b0f592671f04ee70076e: KeyboardProbe.cpp counts requests and leaves them unanswered. Reuse the existing WN8030/HID worker structure; authentication needs an implementation on Uke. |
| Protocol | Match stock MiDevAuthService/KeyboardAuthHelper and the upstream piano command format: auth route 0x4f, MIAUTH init, select an official offline key from the returned metadata, fresh kernel RNG challenge, verify the cover token, return a genuine TA-generated host token for mutual authentication. |
| Trusted application | Unchanged signed devauth.mdt plus b00..b08 from Uke OS4.0.4.0.XOZCNXM modem.img. All ten input hashes and ELF segment lengths are checked by KeyboardAuthFirmware.json/keyboard-auth-assets.py. The signed blob stays in the local cache; the final kernel carries it in __DATA_CONST. |
| Shared SCM | Sm7675Scm owns serialization, interrupted-call sessions, WAITQ IRQ/ACK/RESUME and busy retries for both existing PAS calls and QSEE owners 48/50. Five-argument sends use a physical extended-argument array. |
| Shared memory | Match the effective Uke FDT: qtee_shmbridge has no support-hypervisor property. Enable the bridge, register only private contiguous pages with HLOS VMID3 and secure read/write access, preserve uncertain outstanding buffers. |
| Runtime | Dedicated crypto worker; no secure call blocks the keyboard worker. Generation counters discard results from detached covers. Check response route/length/checksum, bound retries, and log phase/error without UID/challenge/token data. Stock step5 does not wait for an acknowledgment. |
| Regression | ASan/UBSan runs production protocol/transport code: malformed/truncated responses, duplicate challenge, verification rejection, mutual/one-way flow, stale generation, firmware hash failure, signed TA load, bridge/extended arguments and uncertain ownership. Existing HID/power/wake checks retained. |
| Hardware qualification | Verify real TA loading and cryptographic success, then extended idle typing/trackpad and automatic backlight off in one matched boot. Current device logs demonstrate repeated unanswered requests; the new handshake is not yet hardware-tested. |

Default builds require the pinned local TA inputs. Restore them with `python3 scripts/stage-keyboard-auth.py /path/to/stock/modem.img`; the ordinary `./unixnu build kernel` and `./unixnu build payload` then include authentication without extra arguments. No key material is emitted to diagnostic logs. QSEE listener requests and uncertain calls are recorded as failures; no host secure-storage listener is synthesized.

## First authentication hardware run

On 13c3f4443941, boot FFACCFBC-2239-4429-B9C1-BA8E0A3B788E, the owner reports initial keyboard/trackpad response. Valid 26-byte initialization and 32-byte mutual challenge responses arrive. Authentication then stops with phase6/error20 immediately after bridge-enable succeeds, before any bridge-create or TA lookup. The failure is inside buffer allocation/preparation/range admission. The first implementation incorrectly capped physical pages below 4 GiB. QSEE v4+ and Uke's working PAS metadata use 64-bit physical addresses; the correction reuses its full-width page mask, retains alignment/contiguity/overflow checks, and adds separate failure logs for allocation, prepare and physical-span admission. The transport regression starts allocations at 6 GiB and exercises the actual production path, so the old mask is rejected. The owner subsequently reports input loss after idle with the backlight still on. The matched live counters freeze at keyboard68/touchpad2057 and input_ms358197 while auth requests reach7 and initialization/challenge responses each reach21. The full-width-address candidate 3c73e595891f has passed formal builds and complete image readback; it awaits current flashing authorization.

## QTEE object transport correction

Boot 808C3DB8-F142-429B-9624-08D4E844BA6D with address candidate 3c73e595891f passes full-width allocations and both shared bridge registrations at physical addresses around 0x990400000. Legacy owner50/service1/command1 loading returns x0=-1. No idle test was requested after this startup failure.

The exact stock Uke libQSEEComAPI uses QTEE objects: service122, loader lookup op2/counts1011, loader load op0/counts1101, application command op0/counts424. The correction uses owner50/service6/invoke2 and callback-response1, privileged kernel root registration op5, bounded object arguments and private memory mapping callbacks. The signed TA is reconstructed at its original ELF segment offsets, matching the stock loader's input rather than the older concatenated-MDT format. No key material is changed. Image and command mappings stay pinned for secure object lifetime; failed or uncertain invocations never reclaim referenced pages. Unsupported callbacks return an explicit object error.

Production transport tests model loader lookup/load and MAP_REGION callbacks, assert the exact 4/2/4 application ABI, and reject modified output slots, oversized output and malformed callbacks. Real TA object loading, cryptographic success and subsequent extended-idle behavior require hardware qualification.

## Client registration correction

Boot A67D4010-F8D3-4A26-86F0-40D36629B423 (0ab90f3b6d90) reaches QTEE invoke with x0=0/type0 but root op5 returns no environment object; startup fails error33 before service122. No idle test was requested. The stock library uses an explicit credential registration helper; the existing userspace reference registers root op2 with a credential object. The correction uses that ABI and a bounded CBOR credentials callback for native kernel UID0, without inventing an Android identity. Empty environment, callback offsets/lengths and stale generations remain checked. Real environment/service/app creation must pass before idle tests.

## Complete stock credential schema

Boot E0A29CCB-834B-4E30-BCA0-AD790952AD22 (658c19fd987b) reaches a root op2 credential callback, but registration finishes with object result1 and no environment. No idle testing was requested. The exact Uke libminkdescriptor, now decoded, encodes both UID at CBOR key1 and current system-clock milliseconds at key6. The prior minimal UID-only object omitted key6. The correction reads the real XNU calendar clock, encodes the milliseconds as big-endian CBOR, and matches stock read-only IIO length, offset, EOF10 and write-rejection1 semantics. The production callback regression verifies an independently calculated fixed clock value. Native kernel UID0 remains the caller identity; no Android process identity is imitated. Startup success still requires hardware evidence.

## Shared-memory ownership correction

On debd59cf82c1, boot 198BFD0C-2C43-4FCE-89CF-1D8F9F6E864B, QTEE returns callback-needed type3, but the host reads object0/op0/counts0. The preceding bridges succeeded and the keyboard init/challenge reports remain valid. The backend previously had only DSB ordering and no cache publication or receive invalidation. The correction follows the board's established TouchProbe DMA cache ownership sequence: publish signed image, command and invocation pages with clean+invalidate, then invalidate invocation/response pages on return before parsing. Callback responses are published before resume. Zero/non-NS callback object headers are rejected without submitting an invented callback response; uncertain mappings remain pinned. A dual CPU/secure-memory-view fixture exposes updates only at publication/acquisition, and an intentionally removed cache transition must fail the same regression. Hardware correlation of this correction remains open; no idle test is requested while startup auth fails.

## Mapping buffer ABI correction

Boot DE3A2C3D-DCF4-4814-9BFA-348049A03190 (7725a288c269) confirms that cache ownership correction enables both credential callbacks and successful environment/service122 acquisition. Loader lookup reports23 (not loaded); load returns10 (invalid buffer) after MAP_REGION succeeds. Qualcomm public IAppLoader.idl defines those errors. The exact OEM smcinvoke mapping callback preserves the supplied BO size; its native paddr/length/permission structure is 24 bytes including tail padding. The implementation had shrunk that BO to the 20-byte field sum. Preserve the requested size, clear tail padding when present, and record only mapping metadata lengths. Production dual-view tests request a 24-byte BO and reject an intentionally restored 20-byte shrink. Real TA loading and authentication remain hardware qualification steps; no idle test was requested on this failing boot.

## Native signed-buffer loader

On 642959c88d99, boot C1027056-EDA7-43D3-8CD0-A273B13D48B3, mapping info_bytes is actually20 and preserving it still yields loader INVALID_BUFFER10. The preceding24-byte shrink hypothesis does not explain this device. Credentials/environment/service122 remain successful; no idle tests were requested.

Qualcomm's public minkipc e653d7801d37d26c3cbe8ff4539dd78d6c8de8e9 provides CAppLoader_UID3 and loadFromBuffer op0 BI1/OO1, used by its official smcinvoke client and minkdaemon. When the legacy region path returns exactly INVALID_BUFFER10 and has no uncertain outstanding call, use that native signed-buffer loader, retain its app controller, then retrieve the loaded application's stock architecture/command wrapper through service122. Signature failures and other region errors do not trigger this fallback. Invocation capacity is256KiB each way, enough for the147544-byte ELF and bounded headers; the unchanged signed bytes are copied through the existing cache-maintained transport. Production dual-view tests cover successful fallback, native signature rejection, and subsequent genuine verify/token commands. Hardware success remains to be checked before idle testing.

## Reuse the native application's existing controller

Boot E4094F37-FF88-42E1-8EF9-3864EE87CAC5 (b347b0dacabe) successfully loads the signed TA with native service3 and receives controller5. The subsequent stock service122 connect fails with24 (APP_MAX_CLIENT_CONNECTIONS), leaving app0. Follow Qualcomm official smcinvoke_client loadApp: use IAppController_getAppObject op2/OO1 on the existing controller instead of opening a second app connection. The returned object supports the same4/2/4 command ABI used by the official client. Architecture comes from the pinned, integrity-checked ELF64 header. The production dual-view regression explicitly rejects a second service122 connection after native load and requires the controller's app object before verify/token operations. Cryptographic success and idle hardware qualification remain pending; no idle test was requested on this startup failure.

## Check the returned object's command ABI

Boot59398204-2B46-4802-8160-8ABC0D739382 (e31e0e28364b) loads object5 successfully, but getAppObject op2/OO1 returns2. The public controller interface is not supported by that object on this firmware. Its actual command ABI remains to be tested. For a definite unsupported result with no outstanding call, the next candidate submits the real devauth verify command directly to the loaded object. This is an interface compatibility candidate, not a claim that authentication has succeeded. Any object/TA rejection stops the handshake; only successful TA verification followed by genuine host-token generation can send step5. Production dual-view regression covers both wrapper and direct-command object forms and verifies that direct cryptographic rejection never produces a host token. No idle test was requested.

## Consolidated native-to-legacy connection handoff

The owner explicitly requests a complete offline audit before another candidate, after repeated interface guesses. Boot BA5708D0-5054-4115-8221-6FAFDD1EE33B confirms that the loaded native controller rejects direct legacy commands too. Remove the rejected region-load, getAppObject and direct-controller-command execution branches. The consistent lifecycle is: legacy lookup; if absent, native signed ELF load; IAppController.disconnect op4/counts0; Object_release65535/counts0; legacy service122 connection; actual TA verify and token generation. Official IDL defines disconnect as closing the client while leaving the TA loaded. The reference OS4.0.4.0 tz image has the matching disconnect dispatcher and clears its app reference after successful disconnect. It is a reference image, not a hash-matched dump of the device's currently installed TZ partition.

The production dual-view fixture enforces the one-client limit, disallows legacy connection until disconnect and release complete, and models every failure boundary: load/signature rejection, disconnect rejection, disconnect transport failure, release transport failure, legacy connection rejection, verify rejection, uncertain ownership and stale generations. Failed handoff never sends a host token. This completes the host-side consolidated candidate; real startup registration/load/handoff/cryptography must still pass before any idle test.

## Independent region and mapping capabilities

Boot22D6C86D-93BD-496A-B554-30C836E5B012 (1520a83d9d39) confirms that the application actively rejects native disconnect with18. The implementation obeyed that failure and did not release/reconnect. Remove native workarounds and restore the exact stock service122 loading/command path.

The complete memory-object audit found an independent protocol error: the region's NS ID was returned as its own mapping ID. OEM smcinvoke uses distinct region/map server IDs and references; modern qcomtee may reuse the underlying struct, but assigns a fresh CB ID to the returned mapping reference. The correction allocates a fresh mapping capability per map, has16 bounded slots and checked retain/release, supports version1 synchronous/piggyback releases, and never frees backing private pages on a capability drop. Zeroing is published to the secure view. Legacy loading now has one connection: lookup, signed region load if absent, use returned command object; the known ELF architecture avoids an extra connection solely for architecture.

Production dual-view tests reject the original region-ID-as-mapping mutation and missing cache transitions, cover both requested mapping-BO sizes20/24, duplicate release, bounds,100 repeated map/release cycles, TA rejection, stale generation and the stock4096-byte verification response capacity (including a64-byte success fixture); generated tokens remain exactly16 bytes. This consolidated host protocol correction still requires real startup loading and cryptographic evidence before idle tests. Reference OTA TZ is not a live-partition hash match.
