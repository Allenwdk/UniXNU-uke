// SPDX-License-Identifier: BSD-2-Clause-Patent
// WN8030 recovery requires an IRQ-backed read failure. Background reads and
// output requests have independent deadlines; a busy LED cannot stall input.
#ifndef UKE_KEYBOARD_SERVICE_H
#define UKE_KEYBOARD_SERVICE_H
#include <stdint.h>

struct KeyboardService {
    static constexpr uint32_t followupPowerMs = 12000, pollMs = 12000, retryMs = 100, drainBudget = 16;
    uint32_t seen = 0, readFailures = 0, recoveryTries = 0;
    uint64_t powerDue = UINT64_MAX, pollDue = UINT64_MAX, readDue = 0, outputDue = 0, recoveryDue = 0;
    bool statePending = false, recovering = false;

    template <typename IO> void step(IO &io) {
        if (recovering) {
            if (io.now() < recoveryDue) return;
            if (!io.recover()) {
                if (recoveryTries < 5) ++recoveryTries;
                recoveryDue = io.now() + (1000u << recoveryTries);
                return;
            }
            recovering = false;
            recoveryTries = readFailures = 0;
            readDue = outputDue = 0;
            pollDue = io.now();
            statePending = io.attached();
        }

        if (io.now() >= readDue) {
            for (unsigned n = 0; n < drainBudget && seen != io.irqs(); ++n) {
                // The Uke line is idle-high; only captured rising edges are
                // report notifications. A high raw level is not FIFO occupancy.
                const uint32_t announced = io.irqs();
                const int result = io.read();
                if (result == 0) {
                    // MCU ready may lag FIFO empty. Consume stale edges and
                    // back off without treating a successful empty read as a
                    // broken bus, or restarting healthy controller firmware.
                    seen = announced;
                    io.consumed(seen);
                    readFailures = 0;
                    readDue = io.now() + retryMs;
                    break;
                }
                if (result < 0) {
                    readDue = io.now() + retryMs;
                    if (++readFailures >= 3) {
                        io.release();
                        recovering = true;
                        recoveryDue = io.now() + 1000;
                        return;
                    }
                    break;
                }
                seen = announced;
                io.consumed(seen);
                readFailures = 0;
                if (n + 1 == drainBudget && seen != io.irqs())
                    readDue = io.now() + 1; // bounded drain; yield before the next batch
            }
        }
        // The accessory has its own idle timer. Keep the upstream 12-second
        // power vote independent of FIFO polling and output retries.
        if (io.now() >= powerDue) {
            powerDue = io.attached() ? io.now() + followupPowerMs : UINT64_MAX;
            if (io.attached()) io.power();
        }
        if (statePending && io.now() >= outputDue) {
            if (io.apply()) {
                statePending = false;
                outputDue = 0;
            } else {
                outputDue = io.now() + retryMs;
            }
        }
        if (io.now() >= pollDue) {
            if (seen == io.irqs()) io.read(); // an empty FIFO may refuse the read
            pollDue = io.now() + pollMs;
        }
    }

    uint64_t deadline(uint64_t now, uint32_t irqs) const {
        if (recovering) return recoveryDue;
        uint64_t due = pollDue < powerDue ? pollDue : powerDue;
        if (statePending && outputDue < due) due = outputDue;
        if (seen != irqs && readDue < due) due = readDue;
        return due <= now ? now : due;
    }
};

// Keep GPIO98 awake for instant touchpad/key wake while dimming the PWM
// backlight after 30 s without HID input (matching CoreBrightness's timer).
struct KeyboardBacklightIdle {
    static constexpr uint32_t defaultTimeoutMs = 30000;
    uint32_t timeoutMs = defaultTimeoutMs;
    uint64_t due = UINT64_MAX;
    bool dimmed = false;

    uint8_t level(bool inputEnabled, uint8_t requested) const {
        return (inputEnabled && !dimmed) ? requested : 0;
    }
    bool activity(uint64_t now, bool active, uint8_t requested) {
        const bool wasDimmed = dimmed;
        dimmed = false;
        due = (timeoutMs && active && requested > 0) ? now + timeoutMs : UINT64_MAX;
        return wasDimmed && active && requested > 0;
    }
    void sync(uint64_t now, bool active, uint8_t requested) {
        if (!active || !requested) {
            dimmed = false;
            due = UINT64_MAX;
        } else if (!dimmed && timeoutMs && due == UINT64_MAX) {
            due = now + timeoutMs;
        }
    }
    bool expire(uint64_t now, bool active, uint8_t requested) {
        if (!timeoutMs || !active || !requested) {
            dimmed = false;
            due = UINT64_MAX;
            return false;
        }
        if (dimmed) return false;
        if (due == UINT64_MAX) {
            due = now + timeoutMs;
            return false;
        }
        if (now >= due) {
            dimmed = true;
            due = UINT64_MAX;
            return true;
        }
        return false;
    }
    uint64_t deadline(uint64_t now) const {
        if (dimmed || due == UINT64_MAX) return UINT64_MAX;
        return due <= now ? now : due;
    }
};
#endif
