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
