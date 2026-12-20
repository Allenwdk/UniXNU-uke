// SPDX-License-Identifier: BSD-2-Clause-Patent
// Power and volume buttons of the uke board (boot argument sheng-buttons=1), sent as the Consumer Power, Volume Increment and Volume
// Decrement bits of the HID input device's report 2 (drivers/ShengHidInput).
// The devicetree facts: power is the PMK8550 PON (SPMI SID 0, peripheral 0x13, interrupt 7 "pwrkey"), volume down its RESIN (interrupt 6),
// volume up the uke PMXR2230 GPIO 6 (SID 1, peripheral 0x8d, active low with a pull-up, gpio-keys). All three are PMIC peripheral interrupts the
// SPMI arbiter (spmi@c400000, EE 0) gathers into its "periph_irq", PDC pin 1, which the PDC forwards as SPI 481 (qcom,pdc-ranges 0 -> 480).
// Register layout as the mainline spmi-pmic-arb (version 7) and qcom-pdc (version 3.2: the enable bit sits in IRQ_i_CFG) drivers use it:
// per APID in the "chnls" window +0x100 ACC_ENABLE, +0x104 IRQ_STATUS, +0x108 IRQ_CLEAR; the owner's accumulated status words at "intr" +
// 0x1000 * EE + 4 * word; in the peripheral 0x10 RT_STS, 0x11 SET_TYPE, 0x12 POLARITY_HIGH, 0x13 POLARITY_LOW, 0x14 LATCHED_CLR, 0x15 EN_SET.
// The interrupt handler acknowledges and wakes one thread; the thread reads the three levels and reports a change. Nothing polls.
#include <IOKit/IOLib.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IODeviceMemory.h>
#include <kern/thread.h>
#include <kern/clock.h>
#include "UkeButtonState.h"
#include <pexpert/pexpert.h>
extern "C" {
#include "BootResetCore.h"
}

extern "C" int armcpu_spi_attach(uint32_t, bool, void (*)(void *), void *, uint32_t *, uint64_t *) __attribute__((weak_import));
extern "C" bool uke_platform_sleep_ready(void);
extern "C" bool uke_sleep_power_is_blanked(void);
extern "C" void uke_sleep_request_power_button(void);
extern "C" void uke_sleep_cancel_power_button(void);
// [0] stage (1 mapped, 2 configured, 3 armed, -9 masked after an interrupt storm, other negatives: the step that failed), [1] interrupts, [2] reports, [3] pressed mask,
// [4] power APID, [5] GPIO APID, [6] interrupts of other APIDs cleared, [7] PDC version, [8] last error, [9] spurious interrupts
extern "C" {volatile int32_t native_buttons_stats[10];}

namespace {
constexpr uint64_t kCore = 0xc400000, kObsrvr = 0xc440000, kChnls = 0xc500000, kIntr = 0xc4c0000, kCnfg = 0xc42d000, kPdc = 0xb220000;
constexpr uint32_t kPonPpid = 0x013, kGpioPpid = 0x18d;
constexpr uint8_t kPowerBit = 1u << 7, kResinBit = 1u << 6, kGpioBit = 1u << 0;
constexpr uint32_t kAccEnable = 0x100, kIrqStatus = 0x104, kIrqClear = 0x108;
constexpr uint8_t kRtSts = 0x10, kSetType = 0x11, kPolHigh = 0x12, kPolLow = 0x13, kLatchedClr = 0x14, kEnSet = 0x15;
constexpr uint32_t kPdcPin = 1, kSpi = 481, kPdcVersion = 0x1000, kPdcCfg = 0x110, kPdcEnableBank = 0x10;
// Report 2 bits (NativeHidInput): 1 Power, 2 Volume Increment, 3 Volume Decrement.

struct Window {IOMemoryMap *map; volatile uint32_t *va;};
Window gCore, gCnfg, gObs, gChn, gIntr, gPdc;
br_arbiter gArb;
int gPon = -1, gGpio = -1;
uint32_t gApids;
volatile uint32_t gEvents;
void (*volatile gSink)(void *, uint32_t);
void *volatile gSinkContext;
IOLock *gSinkLock;
volatile uint32_t gSinkEpoch;
volatile uint32_t gPending[2];
bool gLatchedWakePress;
bool gIgnorePowerUntilRelease;
uint64_t gWakeSuppressUntilMs;
constexpr uint64_t kPowerLongPressMs = 800;
constexpr uint64_t kWakeSuppressMs = 350;

uint64_t nowMs() {
    uint64_t ns = 0;
    absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
    return ns / 1000000ULL;
}

bool mapWindow(Window &w, uint64_t base, uint64_t size) {
    IODeviceMemory *memory = IODeviceMemory::withRange(base, size);
    w.map = memory ? memory->map(kIOMapAnywhere | kIOMapInhibitCache) : nullptr;
    if (memory) memory->release();
    w.va = w.map ? reinterpret_cast<volatile uint32_t *>(w.map->getVirtualAddress()) : nullptr;
    return w.va != nullptr;
}
volatile uint32_t *apidReg(int apid, uint32_t reg) {return gChn.va + (BR_CHNL_APID_STRIDE * (uint32_t)apid + reg) / 4;}
void fail(int step, int error) {
    native_buttons_stats[8] = error; native_buttons_stats[0] = -step;
    printf("UKE BTN: fail step=%d error=%d pon=%d gpio=%d\n", step, error, gPon, gGpio);
}

// The APID that serves ppid with its interrupts owned by this EE, as the mainline driver chooses it; -1 when there is none.
int findApid(uint32_t ppid) {
    int found = -1;
    for (uint32_t i = 0; i < gApids; ++i) {
        uint32_t map = gCore.va[(BR_APID_MAP + 4 * i) / 4];
        if (!map || ((map >> 8) & 0xfff) != ppid) continue;
        if (ukeButtonOwned(map, gCnfg.va[(BR_CNFG_OWNER + 4 * i) / 4], ppid, gArb.ee)) found = (int)i;
    }
    return found;
}
// Both edges of the given interrupt bits, latched state cleared, then enabled in the peripheral. A command that ends with an error is
// retried with the whole sequence: the peripheral answers NACK while its power state settles (kbd2: the PON reads failed this way once
// at boot, kbd1 the same code succeeded). Returns 0, or (step << 2) | rc of the last failure, step 1..8 within the sequence.
int armPeripheral(int apid, uint8_t bits) {
    for (unsigned attempt = 0; ; ++attempt) {
        uint8_t type = 0, high = 0, low = 0;
        int rc = br_read8(gObs.va, &gArb, apid, kSetType, &type);
        unsigned step = 1;
        if (!rc) {step = 2; rc = br_read8(gObs.va, &gArb, apid, kPolHigh, &high);}
        if (!rc) {step = 3; rc = br_read8(gObs.va, &gArb, apid, kPolLow, &low);}
        if (!rc) {step = 4; rc = br_write8(gChn.va, apid, kSetType, type | bits);}
        if (!rc) {step = 5; rc = br_write8(gChn.va, apid, kPolHigh, high | bits);}
        if (!rc) {step = 6; rc = br_write8(gChn.va, apid, kPolLow, low | bits);}
        if (!rc) {step = 7; rc = br_write8(gChn.va, apid, kLatchedClr, bits);}
        if (!rc) {step = 8; rc = br_write8(gChn.va, apid, kEnSet, bits);}
        if (!rc) {*apidReg(apid, kAccEnable) = 1; return 0;}
        if (attempt == 3) return (int)((step << 2) | (unsigned)rc);
        IOSleep(25);
    }
}

// Primary interrupt context: acknowledge in the arbiter and the peripheral, then wake the thread. An APID that is not ours but raised
// the line only gets its arbiter status cleared (mainline cleanup_irq): reading another APID's registers can end in a synchronous
// external abort (int-227 panicked reading ACC_ENABLE of APIDs it did not own).
void buttonsIrq(void *) {
    bool ours = false;
    for (uint32_t word = 0; word * 32 < gApids; ++word) {
        uint32_t pending = gIntr.va[word];
        while (pending) {
            const int apid = (int)(word * 32 + __builtin_ctz(pending));
            pending &= pending - 1;
            if ((uint32_t)apid >= gApids) continue;
            if (apid != gPon && apid != gGpio) {
                *apidReg(apid, kIrqClear) = 0xff;
                native_buttons_stats[6] = native_buttons_stats[6] + 1;
                continue;
            }
            const uint32_t status = *apidReg(apid, kIrqStatus);
            *apidReg(apid, kIrqClear) = status;
            const uint32_t owned = status & (apid == gPon ? kPowerBit | kResinBit : kGpioBit);
            if (!owned) {
                native_buttons_stats[6] = native_buttons_stats[6] + 1;
                continue;
            }
            // Mask this owned APID until the worker clears its peripheral latch.
            // No SPMI command/spin loop runs with interrupts disabled.
            *apidReg(apid, kAccEnable) = 0;
            __atomic_fetch_or(&gPending[apid == gPon ? 0 : 1], owned, __ATOMIC_RELEASE);
            ours = true;
        }
    }
    __asm__ volatile("dsb sy" ::: "memory");
    // A line that keeps firing without one of our peripherals behind it would hold this core in the handler: after 1000 such interrupts
    // in a row the PDC pin is masked, which drops the line, and stage -9 records it.
    static uint32_t idle;
    if (!ours) {
        native_buttons_stats[9] = native_buttons_stats[9] + 1;
        if (++idle >= 1000) {
            gPdc.va[(kPdcCfg + 4 * kPdcPin) / 4] = 4u;
            __asm__ volatile("dsb sy" ::: "memory");
            native_buttons_stats[0] = -9;
        }
        return;
    }
    idle = 0;
    native_buttons_stats[1] = native_buttons_stats[1] + 1;
    __atomic_fetch_add(&gEvents, 1, __ATOMIC_RELEASE);
    thread_wakeup((event_t)&gEvents);
}

bool sample(UkeButtonState &state, uint32_t &report, bool &ponValid) {
    bool retry = false;
    for (unsigned i = 0; i < 2; ++i) {
        const int apid = i ? gGpio : gPon;
        uint32_t pending = __atomic_exchange_n(&gPending[i], 0u, __ATOMIC_ACQUIRE);
        if (pending) {
            const uint8_t bits = i ? kGpioBit : kPowerBit | kResinBit;
            const int rc = br_write8(gChn.va, apid, kLatchedClr, (uint8_t)pending & bits);
            if (rc) {__atomic_fetch_or(&gPending[i], pending, __ATOMIC_RELEASE); native_buttons_stats[8] = rc; retry = true;}
            else {*apidReg(apid, kAccEnable) = 1; __asm__ volatile("dsb sy" ::: "memory");}
        }
    }
    uint8_t pon = 0, gpio = 0xff;
    const int prc = br_read8(gObs.va, &gArb, gPon, kRtSts, &pon);
    const int grc = br_read8(gObs.va, &gArb, gGpio, kRtSts, &gpio);
    uint64_t ns = 0; absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
    ukeButtonSample(state, !prc, pon, !grc, gpio, ns / 1000000);
    report = state.mask;
    ponValid = !prc;
    if (prc || grc) native_buttons_stats[8] = prc ? prc : grc;
    return retry || prc || grc || ukeButtonDebouncing(state);
}

bool setup() {
    gArb.ee = 0;
    if (!mapWindow(gCore, kCore, 0x3000) || !mapWindow(gCnfg, kCnfg, 0x4000) || !mapWindow(gIntr, kIntr, 0x1000) || !mapWindow(gPdc, kPdc, 0x2000)) {
        fail(1, -12); return false;
    }
    gArb.core = gCore.va; gArb.cnfg = gCnfg.va;
    const uint32_t version = gCore.va[0];
    gApids = gCore.va[BR_FEATURES / 4] & BR_FEATURES_APIDS_MASK;
    if (version < BR_VERSION_V7_MIN || version >= BR_VERSION_V8_MIN || !gApids || gApids > 1024) {fail(2, (int)version); return false;}
    if (!mapWindow(gObs, kObsrvr, ((uint64_t)BR_OBS_APID_STRIDE * gApids + 0xfff) & ~0xfffull) ||
        !mapWindow(gChn, kChnls, (uint64_t)BR_CHNL_APID_STRIDE * gApids)) {fail(3, -12); return false;}
    native_buttons_stats[0] = 1;
    gPon = findApid(kPonPpid); gGpio = findApid(kGpioPpid);
    native_buttons_stats[4] = gPon; native_buttons_stats[5] = gGpio;
    if (gPon < 0 || gGpio < 0) {fail(4, -2); return false;}
    // PMXR2230 LV/MV GPIO6: normal digital input, VIN1 (encoded 0),
    // 30-uA pull-up (encoded 0), enabled. Only this owned GPIO is touched.
    const uint8_t regs[] = {0x40, 0x41, 0x42, 0x46};
    const uint8_t values[] = {0, 0, 0, 0x80};
    for (unsigned i = 0; i < 4; ++i) {
        const int rc = br_write8(gChn.va, gGpio, regs[i], values[i]);
        if (rc) {fail(5, rc); return false;}
    }
    int rc = armPeripheral(gPon, kPowerBit | kResinBit);
    if (!rc && gGpio >= 0) rc = armPeripheral(gGpio, kGpioBit);
    if (rc) {fail(5, rc); return false;}   // stats[8]: (step << 2) | rc, the peripheral's first failing command
    // PDC pin 1: level high, enabled.
    const uint32_t pdcVersion = gPdc.va[kPdcVersion / 4];
    native_buttons_stats[7] = (int32_t)pdcVersion;
    if (pdcVersion >= 0x30200) {
        gPdc.va[(kPdcCfg + 4 * kPdcPin) / 4] = (1u << 3) | 4u;
    } else {
        gPdc.va[(kPdcCfg + 4 * kPdcPin) / 4] = 4u;
        gPdc.va[(kPdcEnableBank + 4 * (kPdcPin / 32)) / 4] |= 1u << (kPdcPin % 32);
    }
    __asm__ volatile("dsb sy" ::: "memory");
    native_buttons_stats[0] = 2;
    if (!armcpu_spi_attach) {fail(6, -78); return false;}
    // The probe runs before the interrupt controller driver has started (int-228: kIOReturnNotReady at 4 s), so wait for it, up to a minute.
    for (unsigned tries = 0;; ++tries) {
        rc = armcpu_spi_attach(32 + kSpi, false, buttonsIrq, nullptr, nullptr, nullptr);
        if (rc != kIOReturnNotReady || tries == 240) break;
        IOSleep(250);
    }
    if (rc) {fail(6, rc); return false;}
    native_buttons_stats[0] = 3;
    return true;
}

void buttonsThread(void *, wait_result_t) {
    thread_set_thread_name(current_thread(), "sheng-buttons");
    if (!setup()) return;
    uint32_t last = ~0u, epoch = ~0u;
    UkeButtonState state = {};
    bool powerHeld = false, powerForwarded = false;
    uint64_t powerDownMs = 0;
    for (;;) {
        const uint32_t seen = __atomic_load_n(&gEvents, __ATOMIC_ACQUIRE);
        uint32_t report = 0;
        bool ponValid;
        const bool retry = sample(state, report, ponValid);
        native_buttons_stats[3] = (int32_t)report;
        const bool sleepCapable = uke_platform_sleep_ready();
        const uint64_t ms = nowMs();
        uint64_t waitMs = 0;
        uint32_t hidReport = report;
        bool triggerPowerSleep = false, triggerPowerCancel = false;
        if (sleepCapable) {
            const bool rawPower = (report & 2u) != 0;
            const bool rawVol = (report & ~2u) != 0;
            if (__atomic_load_n(&gIgnorePowerUntilRelease, __ATOMIC_ACQUIRE)) {
                if (!rawPower) __atomic_store_n(&gIgnorePowerUntilRelease, false, __ATOMIC_RELEASE);
                else hidReport &= ~2u;
                powerHeld = false;
                powerForwarded = false;
            } else if (rawPower) {
                if (!powerHeld) {
                    if (uke_sleep_power_is_blanked()) {
                        __atomic_store_n(&gIgnorePowerUntilRelease, true, __ATOMIC_RELEASE);
                        hidReport &= ~2u;
                        triggerPowerCancel = true;
                    } else if (ms < __atomic_load_n(&gWakeSuppressUntilMs, __ATOMIC_ACQUIRE)) {
                        __atomic_store_n(&gIgnorePowerUntilRelease, true, __ATOMIC_RELEASE);
                        hidReport &= ~2u;
                    } else if (rawVol) {
                        powerHeld = true;
                        powerForwarded = true;
                    } else {
                        powerHeld = true;
                        powerForwarded = false;
                        powerDownMs = ms;
                        hidReport &= ~2u;
                        waitMs = kPowerLongPressMs;
                    }
                } else if (!powerForwarded) {
                    if (rawVol || ms - powerDownMs >= kPowerLongPressMs) {
                        powerForwarded = true;
                    } else {
                        hidReport &= ~2u;
                        waitMs = kPowerLongPressMs - (ms - powerDownMs);
                    }
                }
            } else if (powerHeld) {
                if (!powerForwarded && ms >= __atomic_load_n(&gWakeSuppressUntilMs, __ATOMIC_ACQUIRE))
                    triggerPowerSleep = true;
                powerHeld = false;
                powerForwarded = false;
            }
        } else {
            powerHeld = false;
            powerForwarded = false;
        }
        IOLockLock(gSinkLock);
        if (gSink && ponValid && __atomic_exchange_n(&gLatchedWakePress, false, __ATOMIC_ACQ_REL) &&
            ukeButtonLatchedWakePress(report, last)) {
            if (!sleepCapable) {
                // PON recorded a real press during suspend. If the button was
                // released before this sample, forward both edges in order.
                gSink(gSinkContext, hidReport | 2u);
                last = hidReport | 2u;
                native_buttons_stats[2] = native_buttons_stats[2] + 1;
            }
        }
        if (gSink && (hidReport != last || epoch != gSinkEpoch)) {
            gSink(gSinkContext, hidReport);
            last = hidReport; epoch = gSinkEpoch;
            native_buttons_stats[2] = native_buttons_stats[2] + 1;
            if (native_buttons_stats[2] <= 64 || !(native_buttons_stats[2] % 32))
                printf("UKE BTN: mask=%x irq=%d report=%d err=%d\n", hidReport,
                       native_buttons_stats[1], native_buttons_stats[2], native_buttons_stats[8]);
        }
        IOLockUnlock(gSinkLock);
        if (triggerPowerCancel) uke_sleep_cancel_power_button();
        else if (triggerPowerSleep) uke_sleep_request_power_button();
        uint64_t deadline = 0;
        if (retry) clock_interval_to_deadline(10, kMillisecondScale, &deadline);
        else if (waitMs > 0) clock_interval_to_deadline((uint32_t)waitMs, kMillisecondScale, &deadline);
        const wait_result_t wait = deadline ?
            assert_wait_deadline((event_t)&gEvents, THREAD_UNINT, deadline) : assert_wait((event_t)&gEvents, THREAD_UNINT);
        if (wait == THREAD_WAITING) {
            if (__atomic_load_n(&gEvents, __ATOMIC_ACQUIRE) != seen) clear_wait(current_thread(), THREAD_AWAKENED);
            else thread_block(THREAD_CONTINUE_NULL);
        }
    }
}
}  // namespace

extern "C" void uke_buttons_resume(void) {
    __atomic_store_n(&gIgnorePowerUntilRelease, true, __ATOMIC_RELEASE);
    __atomic_store_n(&gWakeSuppressUntilMs, nowMs() + kWakeSuppressMs, __ATOMIC_RELEASE);
    __atomic_fetch_add(&gEvents, 1u, __ATOMIC_RELEASE);
    thread_wakeup((event_t)&gEvents);
}

extern "C" bool uke_buttons_sleep_armed(void) {
    return native_buttons_stats[0] == 3 &&
        (*apidReg(gPon, kAccEnable) & 1u) != 0;
}

extern "C" uint32_t uke_buttons_sleep_intid(void) {
    return 32 + kSpi;
}

// The ArmCpu hook invokes this on the boot CPU with interrupts masked.
// Preserve the power latch for the normal IRQ and drain the other sources
// sharing the arbiter line, as in the sheng sleep callback.
extern "C" bool uke_buttons_sleep_check(void) {
    if (!uke_buttons_sleep_armed()) return false;
    bool wake = false;
    for (uint32_t word = 0; word * 32 < gApids; ++word) {
        uint32_t pending = gIntr.va[word];
        while (pending) {
            const int apid = (int)(word * 32 + __builtin_ctz(pending));
            pending &= pending - 1;
            if ((uint32_t)apid >= gApids) continue;
            if (apid != gPon && apid != gGpio) {
                *apidReg(apid, kIrqClear) = 0xff;
                continue;
            }
            const uint32_t status = *apidReg(apid, kIrqStatus);
            uint8_t pon = 0;
            if (apid == gPon && (status & kPowerBit) == 0)
                (void)br_read8(gObs.va, &gArb, gPon, kRtSts, &pon);
            if (apid == gPon && ukeButtonPowerWake(pon, status)) {
                wake = true;
                continue;
            }
            *apidReg(apid, kIrqClear) = status;
            const uint8_t owned = (uint8_t)status & (apid == gPon ? kResinBit : kGpioBit);
            if (owned) (void)br_write8(gChn.va, apid, kLatchedClr, owned);
        }
    }
    __asm__ volatile("dsb sy" ::: "memory");
    if (wake) __atomic_store_n(&gLatchedWakePress, true, __ATOMIC_RELEASE);
    return wake;
}

extern "C" void native_buttons_set_sink(void (*sink)(void *, uint32_t), void *context) {
    if (!gSinkLock) return;
    IOLockLock(gSinkLock);
    gSinkContext = context; gSink = sink; gSinkEpoch = gSinkEpoch + 1;
    IOLockUnlock(gSinkLock);
    __atomic_fetch_add(&gEvents, 1u, __ATOMIC_RELEASE);
    thread_wakeup((event_t)&gEvents);
}

// A synthetic press for unattended tests: the mask (report 2 bits) is held for `ms` milliseconds, then released. Returns false without a sink.
extern "C" bool sheng_buttons_press(uint32_t mask, uint32_t ms) {
    void (*sink)(void *, uint32_t) = __atomic_load_n(&gSink, __ATOMIC_ACQUIRE);
    if (!sink) return false;
    sink(gSinkContext, mask);
    IOSleep(ms);
    sink(gSinkContext, 0);
    native_buttons_stats[2] = native_buttons_stats[2] + 2;
    return true;
}

extern "C" void sheng_buttons_probe(void) {
    unsigned enabled = 0;
    if (!PE_parse_boot_argn("sheng-buttons", &enabled, sizeof enabled) || enabled != 1 || native_buttons_stats[0]) return;
    gSinkLock = IOLockAlloc();
    if (!gSinkLock) {fail(7, -12); return;}
    native_buttons_stats[0] = 1;
    thread_t thread = nullptr;
    if (kernel_thread_start(buttonsThread, nullptr, &thread) == KERN_SUCCESS) thread_deallocate(thread);
    else fail(7, -12);
}
