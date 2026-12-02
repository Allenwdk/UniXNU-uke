# Keyboard cover idle wake

| Path | Behavior |
| --- | --- |
| Awake input | An attached, enabled cover receives the upstream 12-second keyboard power vote. The vote has an independent deadline and does not rewrite backlight levels. |
| Accessory wake | The first awake report invalidates the controller-side touchpad and LED caches. The worker reapplies requested state once. Duplicate awake reports do not retrigger it. |
| Cover state | Detach cancels power requests. Hall disable suppresses them; re-enabling input schedules an immediate vote. System sleep pauses the worker. |
| Retry | Empty idle FIFO reads and output failures retain their separate retries. Only three IRQ-backed read failures start controller recovery. |

On Uke/iPadOS 27.0.1 24A446, the owner reproduced no motion before Shift and normal motion after Shift. The matching firmware reply was awake; no detach or controller recovery occurred in that window. Host protocol/service/HID tests and the production wake-handler test pass. Hardware validation of the repair is pending.

Run `scripts/check-keyboard-cover-host.py` and `scripts/check-keyboard-wake-host.py`; the service and WN8030 protocol harnesses are in `package/tests/`.
