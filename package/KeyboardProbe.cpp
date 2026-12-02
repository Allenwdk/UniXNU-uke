// SPDX-License-Identifier: BSD-2-Clause-Patent
// Uke Nanosic keyboard cover on QUP0 SE3. Reuse sheng's HID lifecycle and run
// all I2C transactions and HID submissions on one worker.
#include <IOKit/IOLib.h>
#include <IOKit/IOCatalogue.h>
#include <IOKit/IOMessage.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOService.h>
#include <libkern/c++/OSSharedPtr.h>
#include <libkern/c++/OSUnserialize.h>
#include <kern/thread.h>
#include <kern/clock.h>
#include <pexpert/pexpert.h>
#include <mach/kmod.h>
#include <string.h>
#include "KeyboardService.h"
#include "KeyboardTelemetry.h"
#include "KeyboardAuth.h"
#include "UkeKeyboardAuth.h"
#include "UkeClassRegistration.h"
#include "UkeUsbBoard.h"
extern "C" {
#include "GeniI2c.h"
#include "Wn8030.h"
#include "QcomRpmh.h"
#include "TouchBoard.h"
}

extern kmod_info_t g_kernel_kmod_info;
extern "C" kern_return_t OSKextLoadKextWithIdentifier(const char *);
extern "C" void sheng_keyboard_cover_static_init(void) __asm__("__GLOBAL__sub_I_KeyboardCover.cpp");
extern "C" IOService *sheng_keyboard_cover_allocate(void);
extern "C" IOService *uke_cover_sensor_allocate(void);
extern "C" bool uke_cover_sensor_publish(IOService *, bool);
extern "C" void sheng_keyboard_cover_input(IOService *, const uint8_t *, uint32_t);
extern "C" void sheng_keyboard_cover_enable(IOService *, bool);
extern "C" void sheng_keyboard_cover_output_sink(void (*)(void *, uint8_t), void *);
extern "C" void sheng_keyboard_cover_backlight_sink(void (*)(void *, uint8_t), void *);
extern "C" void sheng_keyboard_cover_backlight_level(IOService *, uint8_t);
extern "C" void sheng_keyboard_cover_mic_mute_sink(void (*)(void *, uint8_t), void *);
extern "C" int armcpu_spi_attach(uint32_t, bool, void (*)(void *), void *, uint32_t *, uint64_t *) __attribute__((weak_import));
extern "C" int armcpu_spi_share(uint32_t, void (*)(void *), void *) __attribute__((weak_import));
// A pinned Uke image used when the chip identifies itself as boot ROM.
extern "C" const uint8_t native_keyboard_firmware[];
extern "C" const uint32_t native_keyboard_firmware_size;

// [0] stage (negative on failure), [1] the failure's detail, [2] engine: protocol << 24 | clock config,
// [3] boot ROM id | state << 8 | state after the header << 16 | state after verify << 24, [4] ms to load the image, [5] controller
// interrupts, [6] frames read, [7] keyboard | consumer << 8 | touchpad << 16 reports passed (low 8 bits each), [8] attached (1/0) |
// attaches << 8 | HID devices that failed to start << 24, [9] lid closed | tablet mode << 1, [10] input enabled,
// [11] I2C failures, [12] engine interrupts, [13] last I2C error | its M_IRQ status << 8, [14] commands sent, [15] authentication
// requests | other frames << 16, [16] touching palms sent as lifted, [17] IRQ registrations (bit 0 GENI, bit 1 TLMM),
// [18] runtime recovery count, [19] MCU status pin, [20] system power state (0 running, 1 asleep)
extern "C" {volatile int32_t native_keyboard_stats[21];}
extern "C" {extern volatile int32_t native_keyboard_hid_stats[6];}
// The cover's last accelerometer sample (x, y, z in 1/256 g, tablet axes) and the number of samples.
extern "C" {volatile int32_t native_keyboard_accel[4];}
// The range of the controller's own touchpad coordinates over every touching contact: X min, X max, Y min, Y max (-1 before the first).
extern "C" {volatile int32_t native_keyboard_touch_range[4] = {-1, -1, -1, -1};}

namespace {
constexpr uint64_t kSe = 0xa8c000, kRsc = 0x17a20000, kCmdDb = 0x81c60000;
constexpr uint32_t kCmdDbSize = 0x20000, kRscTcs = 0xd00;
// Uke drv@2 channel@0 has active TCS 0..2, sleep 3..4 and wake 5..6.
// The remote-processor driver uses active TCS 1 and USB uses active TCS 2.
constexpr unsigned kActiveTcs = 0, kFirstWakeTcs = 5, kWakeTcsCount = 2;
constexpr uint32_t kVoteBits = TB_VOTE_WRAP0_CORE_2X | TB_VOTE_WRAP0_CORE | TB_VOTE_WRAP0_M_AHB |
                               TB_VOTE_WRAP0_S_AHB | (1u << 25);
constexpr uint32_t kHalts[] = {TB_HALT_CORE_2X, TB_HALT_CORE, TB_HALT_M_AHB, TB_HALT_S_AHB, 0x18284};
constexpr uint32_t kRcg = 0x18290, kSeIntid = 32 + 0x164;
// nanosic@4c and xiaomi_hall in uke-live.dts. GPIO12/13 use function slot 2.
constexpr unsigned kStatusPin = 128, kSleepPin = 98, kResetPin = 127, kSdaPin = 12, kSclPin = 13,
                   kIrqPin = 116, kLidPin = 99, kTabletPin = 100, kI2cMux = 2;
constexpr uint32_t kHallPollMs = 50, kGpioPollMs = 16, kBusKHz = 100;
constexpr uint32_t kCtl = 0x0, kIo = 0x4, kIntrCfg = 0x8, kIntrStatus = 0xc;
constexpr uint32_t kIntrEnable = 1u, kIntrRawStatus = 1u << 4, kIntrDetection = 3u << 2, kIntrPolarity = 1u << 1;
constexpr uint32_t kIntrWakeEnable = 1u << 7;

struct Region {OSSharedPtr<IOMemoryMap> keep; uintptr_t va = 0;};
bool mapRegion(uint64_t phys, uint64_t length, Region &region) {
    IODeviceMemory *memory = IODeviceMemory::withRange(phys, length);
    if (!memory) return false;
    region.keep = OSSharedPtr<IOMemoryMap>(memory->map(kIOMapAnywhere | kIOMapInhibitCache), OSNoRetain);
    memory->release();
    region.va = region.keep ? static_cast<uintptr_t>(region.keep->getVirtualAddress()) : 0;
    return region.va != 0;
}
uint32_t rd32(uintptr_t base, uint32_t reg) {return *reinterpret_cast<volatile uint32_t *>(base + reg);}
void wr32(uintptr_t base, uint32_t reg, uint32_t value) {
    *reinterpret_cast<volatile uint32_t *>(base + reg) = value;
    __asm__ volatile("dsb sy" ::: "memory");
}
uint32_t ioRd(void *ctx, uint32_t reg) {return rd32(reinterpret_cast<uintptr_t>(ctx), reg);}
void ioWr(void *ctx, uint32_t reg, uint32_t value) {wr32(reinterpret_cast<uintptr_t>(ctx), reg, value);}
uint64_t nowMs() {uint64_t ns; absolutetime_to_nanoseconds(mach_absolute_time(), &ns); return ns / 1000000;}
uint64_t deadlineMs(uint32_t ms) {uint64_t d; clock_interval_to_deadline(ms, kMillisecondScale, &d); return d;}
void stage(int step) {native_keyboard_stats[0] = step;}
bool fail(int step, int32_t detail) {
    native_keyboard_stats[1] = detail;
    native_keyboard_stats[0] = -step;
    IOLog("UKE KBD: stage=%d error=%d\n", step, detail);
    return false;
}
void bump(unsigned index, int32_t by = 1) {native_keyboard_stats[index] = native_keyboard_stats[index] + by;}

struct Keyboard {
    Region gcc, se;
    Region pin[8];
    GeniI2c bus;
    IOSimpleLock *busLock;
    uint8_t backlight;
    uint8_t appliedTouchpad, appliedCaps, appliedMic, appliedBacklight;
    uint8_t reportedSleep, reportedBacklight;
    uint16_t fnHeld;
    // Interrupt state: written by the handlers, read by the thread.
    volatile int busResult;
    volatile uint32_t mcuIrqs;
    volatile uint32_t capsWanted, micWanted, backlightWanted, backlightRequests, outputRequests;
    // Thread state.
    uint32_t outputSeen, backlightSeen, powerSeen;
    uint8_t lastHallSample;
    bool attached, inputEnabled, lid, tablet, caps, mic, micKeyDown, busInterrupt, gpioInterrupt, asleep;
    uint64_t hallPoll, hidRetry;
    uint64_t diagnosticDue;
    uint32_t diagnosticEmpty, diagnosticBad, diagnosticKinds[4];
    bool diagnostic;
    KeyboardTelemetry telemetry;
    KeyboardAuth authentication;

    KeyboardService service;
    KeyboardBacklightIdle backlightIdle;
    IOService *hid, *coverSensor;
    bool classRegistered, coverSensorReported;
    uint8_t frame[WN8030_FRAME_BYTES];
    uint8_t command[1 + WN8030_DATA_COMMAND_BYTES];
};
Keyboard *gKb;
volatile uint32_t gWake;      // the thread's event
volatile uint32_t gBusWake;   // a transfer ended
uint32_t gPowerEvents;
bool gSystemAsleep;
uintptr_t gLidGpio;
bool gCoverClosed;

enum PinIndex {PinStatus, PinSleep, PinReset, PinSda, PinScl, PinIrq, PinLid, PinTablet};
constexpr unsigned kPins[] = {kStatusPin, kSleepPin, kResetPin, kSdaPin, kSclPin, kIrqPin, kLidPin, kTabletPin};
constexpr PinIndex kBusPins[] = {PinSda, PinScl};
uintptr_t pin(PinIndex i) {return gKb->pin[i].va;}
void setOutput(PinIndex i, bool high) {wr32(pin(i), kIo, high ? 2u : 0u);}
// Uke OEM Nanosic_PM_try_wakeup calls Nanosic_GPIO_sleep(1), which writes
// raw GPIO98 high. Nanosic_PM_sleep writes raw low. This is an awake line,
// despite the legacy sleep_pin name; do not reuse logical GPIO polarity.
void setControllerAwake(bool awake) {setOutput(PinSleep, awake);}
bool level(PinIndex i) {return rd32(pin(i), kIo) & 1u;}

// The engine interrupt: the transfer core moves FIFO words and reports the end; the thread is woken only then.
void busIrq(void *) {
    Keyboard *kb = gKb;
    IOSimpleLockLock(kb->busLock);
    const int result = geni_i2c_poll(&kb->bus);
    if (result != GeniPending) __atomic_store_n(&kb->busResult, result, __ATOMIC_RELEASE);
    IOSimpleLockUnlock(kb->busLock);
    bump(12);
    if (result != GeniPending) thread_wakeup((event_t)&gBusWake);
}

// The shared TLMM summary interrupt: this driver's pins only.
void tlmmIrq(void *) {
    Keyboard *kb = gKb;
    if (rd32(pin(PinIrq), kIntrStatus) & 1u) {
        wr32(pin(PinIrq), kIntrStatus, 0);
        __atomic_fetch_add(&kb->mcuIrqs, 1, __ATOMIC_RELEASE);
        thread_wakeup((event_t)&gWake);
    }
}

// One transfer: started under the lock the interrupt handler takes, then the thread sleeps until the handler reports its end or the
// deadline of the current step passes (then the core cancels, then aborts).
bool mainCommandActive() {return rd32(gKb->se.va, 0x40) & 1u;}

template <typename Start> int transfer(Start start, uint32_t bytes) {
    Keyboard *kb = gKb;
    const uint32_t ms = 10 + bytes * 9 * 2 / kBusKHz;
    // CMD_DONE can precede the clearing of M_CMD_ACTIVE. Starting a new
    // transaction during that interval raises CMD_OVERRUN.
    for (unsigned us = 0; us < 1000 && mainCommandActive(); us += 5) IODelay(5);
    IOInterruptState state = IOSimpleLockLockDisableInterrupt(kb->busLock);
    kb->busResult = GeniPending;
    const bool active = mainCommandActive();
    const int started = active ? -1 : start(&kb->bus);
    IOSimpleLockUnlockEnableInterrupt(kb->busLock, state);
    if (started) {
        bump(11);
        native_keyboard_stats[13] = active ? GeniErrBusy : GeniErrState;
        return GeniFailed;
    }
    int result = GeniPending;
    for (unsigned step = 0; step < 4 && result == GeniPending; ++step) {
        const uint64_t deadline = deadlineMs(ms);
        wait_result_t waited = THREAD_AWAKENED;
        while ((result = __atomic_load_n(&kb->busResult, __ATOMIC_ACQUIRE)) == GeniPending && waited != THREAD_TIMED_OUT) {
            const uint64_t watchdog = deadlineMs(kb->busInterrupt ? 2 : 1);
            assert_wait_deadline((event_t)&gBusWake, THREAD_UNINT, watchdog < deadline ? watchdog : deadline);
            if ((result = __atomic_load_n(&kb->busResult, __ATOMIC_ACQUIRE)) != GeniPending) {clear_wait(current_thread(), THREAD_AWAKENED); break;}
            waited = thread_block(THREAD_CONTINUE_NULL);
            if (waited != THREAD_TIMED_OUT) continue;
            state = IOSimpleLockLockDisableInterrupt(kb->busLock);
            result = __atomic_load_n(&kb->busResult, __ATOMIC_ACQUIRE);
            if (result == GeniPending) {
                result = geni_i2c_poll(&kb->bus);
                if (result != GeniPending) __atomic_store_n(&kb->busResult, result, __ATOMIC_RELEASE);
            }
            IOSimpleLockUnlockEnableInterrupt(kb->busLock, state);
            if (mach_absolute_time() < deadline) waited = THREAD_AWAKENED;
        }
        if (result != GeniPending) break;
        // This step's deadline passed: cancel, then abort, then give up (geni_i2c_timeout).
        state = IOSimpleLockLockDisableInterrupt(kb->busLock);
        result = __atomic_load_n(&kb->busResult, __ATOMIC_ACQUIRE);
        if (result == GeniPending) result = geni_i2c_timeout(&kb->bus);
        IOSimpleLockUnlockEnableInterrupt(kb->busLock, state);
    }
    if (result != GeniDone) {
        bump(11);
        native_keyboard_stats[13] = (int32_t)(kb->bus.error | (kb->bus.error_status << 8));
    }
    return result == GeniPending ? GeniFailed : result;
}

bool romWrite(uint8_t value) {
    return transfer([value](GeniI2c *g) {return geni_i2c_start_write(g, WN8030_REG_WRITE, value);}, 2) == GeniDone;
}
int romRead() {
    if (transfer([](GeniI2c *g) {return geni_i2c_start_read_combined(g, WN8030_REG_WRITE);}, 2) != GeniDone) return -1;
    return gKb->bus.data;
}
int romState() {return romWrite(WN8030_ROM_STATE) ? romRead() : -1;}
bool writeBuffer(const uint8_t *bytes, uint32_t length) {
    return transfer([bytes, length](GeniI2c *g) {return geni_i2c_start_write_buffer(g, bytes, length);}, length) == GeniDone;
}
bool readFrame() {
    static const uint8_t reg = WN8030_REG_READ;
    uint8_t *frame = gKb->frame;
    return transfer([frame](GeniI2c *g) {return geni_i2c_start_read_buffer(g, &reg, 1, frame, WN8030_FRAME_BYTES);},
                    1 + WN8030_FRAME_BYTES) == GeniDone;
}
bool control(uint8_t command, uint8_t value) {
    uint8_t out[1 + WN8030_COMMAND_BYTES];
    const uint32_t n = wn8030_control(out, command, &value, 1);
    const bool ok = n && writeBuffer(out, n);
    if (ok) bump(14);
    else if (command == WN8030_CMD_KEYBOARD_POWER)
        IOLog("UKE KBD: power request failed bus=0x%x\n", native_keyboard_stats[13]);
    return ok;
}

bool sendIfChanged(uint8_t command, uint8_t value, uint8_t &applied) {
    if (value == applied) return true;
    if (!control(command, value)) return false;
    if (command == WN8030_CMD_BACKLIGHT && (!applied || !value || applied == 0xff))
        IOLog("UKE KBD: backlight applied=%u requested=%u enabled=%u\n", value, gKb->backlight, gKb->inputEnabled);
    applied = value;
    return true;
}

void invalidateOutput() {
    Keyboard *kb = gKb;
    kb->appliedTouchpad = kb->appliedCaps = kb->appliedMic = kb->appliedBacklight = 0xff;
    kb->reportedSleep = kb->reportedBacklight = 0xff;
}

bool setupPins() {
    for (unsigned i = 0; i < sizeof kPins / sizeof *kPins; ++i)
        if (!mapRegion(TB_TLMM_BASE + tb_tlmm_ctl(kPins[i]), 0x1000, gKb->pin[i])) return fail(1, (int32_t)kPins[i]);
    wr32(pin(PinIrq), kIntrCfg, rd32(pin(PinIrq), kIntrCfg) & ~kIntrEnable);
    setOutput(PinReset, true); wr32(pin(PinReset), kCtl, 1u << 9);            // released, no pull, 2 mA
    setControllerAwake(false); wr32(pin(PinSleep), kCtl, 1u << 9 | 1u);      // asleep: raw low, pull-down
    wr32(pin(PinStatus), kCtl, 0);                                            // input, no pull
    wr32(pin(PinIrq), kCtl, rd32(pin(PinIrq), kCtl) & 3u);                    // input, pull as found
    for (PinIndex i : kBusPins) wr32(pin(i), kCtl, tb_pin_cfg(kI2cMux, 0));
    // OEM ADSP configures these Hall GPIOs and signals the AP through SMP2P.
    // Like the OEM Hall driver, the AP reads their raw levels.
    __atomic_store_n(&gLidGpio, pin(PinLid), __ATOMIC_RELEASE);
    return true;
}

// Program the AP's wake TCS buffer without triggering it. Preserve any
// occupied command slots inherited from the firmware.
bool programWake(uintptr_t rsc, const QcomRscLayout &layout, unsigned slots,
                 const uint32_t (&addresses)[2][3], const uint32_t (&values)[2][3]) {
    constexpr uint32_t kCommands = 6, kWrite = 8u | (1u << 8) | (1u << 16);
    for (unsigned id = kFirstWakeTcs; id < kFirstWakeTcs + kWakeTcsCount; ++id) {
        const uint32_t base = kRscTcs + id * layout.tcs_stride;
        const uint32_t enabled = rd32(rsc, base + layout.cmd_enable);
        if (!rd32(rsc, base + layout.status) || (rd32(rsc, base + layout.control) & (1u << 24))) continue;
        for (unsigned slot = 0; slot + kCommands <= slots; ++slot) {
            const uint32_t mask = ((1u << kCommands) - 1u) << slot;
            if (enabled & mask) continue;
            for (unsigned i = 0; i < kCommands; ++i) {
                const uint32_t command = base + (slot + i) * layout.cmd_stride;
                wr32(rsc, command + layout.cmd_msgid, kWrite);
                wr32(rsc, command + layout.cmd_addr, addresses[i / 3][i % 3]);
                wr32(rsc, command + layout.cmd_data, values[i / 3][i % 3]);
            }
            wr32(rsc, base + layout.wait_for_cmpl, rd32(rsc, base + layout.wait_for_cmpl) | mask);
            wr32(rsc, base + layout.cmd_enable, enabled | mask);
            return (rd32(rsc, base + layout.cmd_enable) & mask) == mask;
        }
    }
    return false;
}

bool setupRails() {
    struct CmdDbCopy {uint8_t *bytes = static_cast<uint8_t *>(IOMallocData(kCmdDbSize)); ~CmdDbCopy() {if (bytes) IOFreeData(bytes, kCmdDbSize);}} copy;
    if (!copy.bytes) return fail(2, -12);
    Region db, rsc;
    if (!mapRegion(kCmdDb, kCmdDbSize, db) || !mapRegion(kRsc, 0x10000, rsc)) return fail(2, -12);
    for (uint32_t i = 0; i < kCmdDbSize; i += 4) {const uint32_t w = rd32(db.va, i); memcpy(copy.bytes + i, &w, 4);}
    const struct {const char *name; uint32_t address;} rails[] = {{"ldob22", 0x42800}, {"ldob23", 0x42900}};
    uint32_t addresses[2][3];
    const uint32_t values[2][3] = {{3300, 7, 1}, {1800, 7, 1}};
    for (unsigned i = 0; i < 2; ++i) {
        QcomRpmhResource resource{};
        if (qcom_cmd_db_find(copy.bytes, kCmdDbSize, rails[i].name, &resource) ||
            resource.address != rails[i].address) return fail(2, 0x100 + (int32_t)i);
        addresses[i][0] = resource.address;
        addresses[i][1] = resource.address + 8;
        addresses[i][2] = resource.address + 4;
    }
    const uint32_t id = rd32(rsc.va, 0), config = rd32(rsc.va, 0xc);
    const unsigned slots = config >> 27, channels = (config >> 12) & 0x3f;
    if (((id >> 16) & 0xff) != 3 || slots < 3 || slots > 16 || channels <= kActiveTcs)
        return fail(2, 0x200);
    const QcomRscLayout layout = qcom_rsc_layout(id);
    const uint32_t base = kRscTcs + kActiveTcs * layout.tcs_stride;
    constexpr uint32_t kCmdComplete = (1u << 8) | (1u << 16), kCmdStatus = 0x40, kTriggered = 1u << 24;
    for (unsigned rail = 0; rail < 2; ++rail) {
        if (!rd32(rsc.va, base + layout.status) || (rd32(rsc.va, base + layout.control) & kTriggered) ||
            rd32(rsc.va, base + layout.cmd_enable)) return fail(2, 0x300 + (int32_t)rail);
        QcomRpmhWrite writes[16];
        const unsigned n = qcom_rpmh_active_request(&layout, kActiveTcs, addresses[rail], values[rail], 3, writes, 16);
        for (unsigned i = 0; i < n; ++i) wr32(rsc.va, kRscTcs + writes[i].offset, writes[i].value);
        int error = 0;
        for (unsigned i = 0; i < 3; ++i) {
            const uint32_t status = base + kCmdStatus + i * layout.cmd_stride;
            for (unsigned us = 0; (rd32(rsc.va, status) & kCmdComplete) != kCmdComplete && us < 5000; ++us) IODelay(1);
            if ((rd32(rsc.va, status) & kCmdComplete) != kCmdComplete) {
                error = 0x400 + (int32_t)(rail * 3 + i);
                break;
            }
        }
        // Drain a late completion before clearing any TCS registers.
        for (unsigned us = 0; !rd32(rsc.va, base + layout.status) && us < 5000; ++us) IODelay(1);
        if (!rd32(rsc.va, base + layout.status)) return fail(2, 0x500 + (int32_t)rail);
        const unsigned done = qcom_rpmh_finish(&layout, kActiveTcs, writes, 16);
        for (unsigned i = 0; i < done; ++i) wr32(rsc.va, kRscTcs + writes[i].offset, writes[i].value);
        if (error) return fail(2, error);
    }
    const bool wake = channels >= kFirstWakeTcs + kWakeTcsCount && programWake(rsc.va, layout, slots, addresses, values);
    IOLog("UKE KBD: ldob22=3300mV ldob23=1800mV wake=%u\n", wake);
    return true;
}

bool setupClocks() {
    Keyboard *kb = gKb;
    if (!kb->gcc.va && !mapRegion(TB_GCC_BASE, 0x60000, kb->gcc)) return fail(3, -12);
    const uintptr_t gcc = kb->gcc.va;
    {
        AppsSmmuLock lock;
        wr32(gcc, TB_GCC_VOTE_ENABLE, rd32(gcc, TB_GCC_VOTE_ENABLE) | kVoteBits);
    }
    for (unsigned i = 0; i < 2000; ++i) {
        bool running = true;
        for (uint32_t reg : kHalts) {
            const uint32_t v = rd32(gcc, reg);
            if ((v & TB_CBCR_CLK_OFF) && !(v & 2u)) running = false;
        }
        if (running) return true;
        IODelay(10);
    }
    return fail(3, -60);   // never touch an engine without running clocks
}

bool setupBus() {
    Keyboard *kb = gKb;
    if (!kb->se.va && !mapRegion(kSe, TB_SE_SIZE, kb->se)) return fail(3, -12);
    const uintptr_t se = kb->se.va, rcg = kb->gcc.va + kRcg;
    constexpr uint32_t kDfsCommand = 0x14, kDfsPerfConfig = 0x1c, kDfsLevels = 8;
    constexpr uint32_t kRateMask = 0x371f, kTcxoDiv1 = 1;
    const uint32_t proto = (rd32(se, GENI_FW_REVISION) >> 8) & 0xff;
    native_keyboard_stats[2] = (int32_t)(proto << 24 | (rd32(se, GENI_CLK_CFG) & 0xffffff));
    if (proto != GENI_PROTO_I2C || (rd32(se, GENI_IF_DISABLE) & 1u) || (rd32(se, 0x40) & 0x1001u))
        return fail(3, (int32_t)(0x200 | proto));
    unsigned level = 0;
    if (rd32(rcg, kDfsCommand) & 1u) {
        while (level < kDfsLevels && (rd32(rcg, kDfsPerfConfig + 4 * level) & kRateMask) != kTcxoDiv1) ++level;
        if (level == kDfsLevels) {
            // As with the Uke backlight bus, an enabled inherited zero divider means divide-by-one.
            level = rd32(se, 0x7c);
            if (level >= kDfsLevels || (rd32(rcg, kDfsPerfConfig + 4 * level) & kRateMask))
                return fail(3, 0x300);
        }
    } else {
        const uint32_t cfg = rd32(rcg, TB_RCG_CFG);
        if ((cfg & kRateMask) != kTcxoDiv1) {
            wr32(rcg, TB_RCG_CFG, (cfg & ~kRateMask) | kTcxoDiv1);
            wr32(rcg, TB_RCG_CMD, rd32(rcg, TB_RCG_CMD) | 1u);
        }
        for (unsigned us = 0; (rd32(rcg, TB_RCG_CMD) & 1u) && us < 2000; ++us) IODelay(1);
        if (rd32(rcg, TB_RCG_CMD) & (1u | (1u << 31))) return fail(3, 0x301);
    }
    // Standard-mode 100 kHz from 19.2 MHz, per the GENI driver's clock table.
    wr32(se, 0x28, rd32(se, 0x28) | 0x7fu);
    wr32(se, 0xe30, rd32(se, 0xe30) | 0xfu);
    wr32(se, 0x24, 0x7fu);
    wr32(se, 0x20, 1u);
    wr32(se, 0xe18, 0u);
    wr32(se, 0x7c, level);
    wr32(se, GENI_CLK_CFG, 7u << 4 | 1u);
    wr32(se, GENI_SCL_COUNTERS, 10u << 20 | 12u << 10 | 26u);
    const GeniIo io = {ioRd, ioWr, reinterpret_cast<void *>(se)};
    uint32_t config = 0;
    const auto state = IOSimpleLockLockDisableInterrupt(kb->busLock);
    const int result = geni_i2c_prepare(&kb->bus, &io, WN8030_ADDRESS, &config);
    IOSimpleLockUnlockEnableInterrupt(kb->busLock, state);
    if (result) return fail(3, (int32_t)config);
    native_keyboard_stats[2] = (int32_t)config;
    return true;
}

// The GENI line is exclusive; the pin interrupts share TLMM with touch and Bluetooth.
void setupInterrupts() {
    Keyboard *kb = gKb;
    IOReturn busRc = kIOReturnUnsupported, gpioRc = kIOReturnUnsupported;
    const uint32_t clear = (7u << TB_TLMM_INTR_TARGET_BIT) | kIntrDetection | kIntrPolarity | kIntrWakeEnable | kIntrEnable;
    const uint32_t cfg = (rd32(pin(PinIrq), kIntrCfg) & ~clear) | (TB_TLMM_INTR_TARGET_APPS << TB_TLMM_INTR_TARGET_BIT) |
                         (1u << 2) | kIntrPolarity | kIntrRawStatus;
    wr32(pin(PinIrq), kIntrCfg, cfg);
    wr32(pin(PinIrq), kIntrStatus, 0);
    if (armcpu_spi_attach) {
        for (unsigned tries = 0; tries < 20; ++tries) {
            busRc = armcpu_spi_attach(kSeIntid, false, busIrq, nullptr, nullptr, nullptr);
            if (busRc != kIOReturnNotReady) break;
            IOSleep(100);
        }
    }
    if (armcpu_spi_share) gpioRc = armcpu_spi_share(TB_TLMM_INTID, tlmmIrq, nullptr);
    kb->busInterrupt = !busRc;
    kb->gpioInterrupt = !gpioRc;
    if (kb->gpioInterrupt) wr32(pin(PinIrq), kIntrCfg, cfg | kIntrEnable);
    native_keyboard_stats[17] = (kb->busInterrupt ? 1 : 0) | (kb->gpioInterrupt ? 2 : 0);
    IOLog("UKE KBD: GENI irq=%d TLMM irq=%d\n", busRc, gpioRc);
}

void resetController() {
    setControllerAwake(false);
    setOutput(PinReset, false);
    IOSleep(2);
    setOutput(PinReset, true);
    IOSleep(500);
    setControllerAwake(true);
    IOSleep(50);
    native_keyboard_stats[19] = level(PinStatus);
}

bool loadImage() {
    Keyboard *kb = gKb;
    const uint64_t start = nowMs();
    uint32_t code = 0;
    const int checked = wn8030_image_check(native_keyboard_firmware, native_keyboard_firmware_size, &code);
    if (checked) return fail(6, checked);
    uint32_t n = wn8030_header_command(kb->command, native_keyboard_firmware, code);
    if (!writeBuffer(kb->command, n)) return fail(6, -10);
    const int header = romState();
    native_keyboard_stats[3] |= (header & 0xff) << 16;
    if (header != Wn8030RomHeader) return fail(6, 0x100 | (header & 0xff));
    for (uint32_t offset = 0, next = 0; offset < code; offset = next) {
        n = wn8030_data_command(kb->command, native_keyboard_firmware, code, offset, &next);
        if (!n || !writeBuffer(kb->command, n)) return fail(6, (int32_t)(0x10000 | offset));
    }
    if (!romWrite(WN8030_ROM_VERIFY)) return fail(6, -11);
    IOSleep(10);
    const int verified = romState();
    native_keyboard_stats[3] |= (verified & 0xff) << 24;
    if (verified != Wn8030RomVerified) return fail(6, 0x200 | (verified & 0xff));
    // Edges of the interrupt line before the firmware runs are not frames.
    kb->service.seen = __atomic_load_n(&kb->mcuIrqs, __ATOMIC_ACQUIRE);
    if (!romWrite(WN8030_ROM_BOOT)) return fail(6, -12);
    IOSleep(50);
    native_keyboard_stats[4] = (int32_t)(nowMs() - start);
    return true;
}

bool startController() {
    Keyboard *kb = gKb;
    kb->service.seen = __atomic_load_n(&kb->mcuIrqs, __ATOMIC_ACQUIRE);
    resetController();
    const int id = romWrite(WN8030_ROM_ID) ? romRead() : -1;
    native_keyboard_stats[3] = id & 0xff;
    if (id == WN8030_BOOT_ID) {
        const int state = romState();
        native_keyboard_stats[3] |= (state & 0xff) << 8;
        if (state != Wn8030RomIdle) return fail(5, 0x100 | (state & 0xff));
        stage(6);
        if (!loadImage()) return false;
    }
    // Stock startup MCU version query from the PianoPogoMcu protocol. A
    // running Uke MCU can return a runtime sync byte to the boot ID request.
    uint8_t version[1 + WN8030_COMMAND_BYTES];
    const uint32_t n = wn8030_version_command(version);
    if (!writeBuffer(version, n) || !control(WN8030_CMD_KEYBOARD_POWER, 1)) return fail(5, 0x200 | (id & 0xff));
    IOLog("UKE KBD: MCU id=0x%02x status=%d firmware=%s\n",
          id & 0xff, native_keyboard_stats[19], id == WN8030_BOOT_ID ? "loaded" : "runtime");
    return true;
}

// The HID class registers once, after its family: its superclass is IOHIDFamily's IOHIDDevice.
bool registerClass() {
    Keyboard *kb = gKb;
    if (kb->classRegistered) return true;
    if (OSKextLoadKextWithIdentifier("com.apple.iokit.IOHIDFamily")) return false;
    void *handle = ukeClassBegin(g_kernel_kmod_info.name);
    if (!handle) return false;
    sheng_keyboard_cover_static_init();
    if (ukeClassEnd(handle)) return false;
    kb->classRegistered = true;
    return true;
}

void ledRequest(void *, uint8_t caps) {
    Keyboard *kb = gKb;
    __atomic_store_n(&kb->capsWanted, caps ? 1u : 0u, __ATOMIC_RELEASE);
    __atomic_fetch_add(&kb->outputRequests, 1, __ATOMIC_RELEASE);
    thread_wakeup((event_t)&gWake);
}

void backlightRequest(void *, uint8_t brightness) {
    Keyboard *kb = gKb;
    __atomic_store_n(&kb->backlightWanted, brightness, __ATOMIC_RELEASE);
    __atomic_fetch_add(&kb->backlightRequests, 1, __ATOMIC_RELEASE);
    __atomic_fetch_add(&kb->outputRequests, 1, __ATOMIC_RELEASE);
    thread_wakeup((event_t)&gWake);
}

void micMuteRequest(void *, uint8_t muted) {
    Keyboard *kb = gKb;
    __atomic_store_n(&kb->micWanted, muted ? 1u : 0u, __ATOMIC_RELEASE);
    __atomic_fetch_add(&kb->outputRequests, 1, __ATOMIC_RELEASE);
    thread_wakeup((event_t)&gWake);
}

bool registerCoverSensorPersonality() {
    // The generic personalities skip a vendor-only interface. Match the
    // built-in Hall sensor explicitly so IOHIDEventDriver publishes the
    // blessed keyboard element as an event and answers state queries.
    static const char personality[] =
        "<array><dict>"
        "<key>CFBundleIdentifier</key><string>com.apple.iokit.IOHIDFamily</string>"
        "<key>IOClass</key><string>IOHIDEventDriver</string>"
        "<key>IOProviderClass</key><string>IOHIDInterface</string>"
        "<key>IOPropertyMatch</key><dict>"
        "<key>Product</key><string>Smart Cover Sensor</string>"
        "<key>VendorID</key><integer>5593</integer>"
        "<key>PrimaryUsagePage</key><integer>65280</integer>"
        "<key>PrimaryUsage</key><integer>41</integer>"
        "</dict></dict></array>";
    OSObject *object = OSUnserializeXML(personality);
    auto *drivers = OSDynamicCast(OSArray, object);
    // The sensor is registered immediately after this personality.
    const bool added = drivers && gIOCatalogue && gIOCatalogue->addDrivers(drivers, false);
    OSSafeReleaseNULL(object);
    return added;
}

IOService *createHid(bool sensor = false) {
    if (!registerClass()) return nullptr;
    OSDictionary *match = IOService::serviceMatching("IOHIDResource");
    IOService *resource = match ? IOService::waitForMatchingService(match, 250000000ULL) : nullptr;
    IOService *device = resource ? (sensor ? uke_cover_sensor_allocate() : sheng_keyboard_cover_allocate()) : nullptr;
    bool started = false, attached = false;
    if (device && device->init()) {
        if (!sensor) sheng_keyboard_cover_backlight_level(device, gKb->backlight);
        attached = device->attach(resource);
        started = attached && device->start(resource);
    }
    if (!started && device) {
        if (attached) device->detach(resource);
        OSSafeReleaseNULL(device);
    }
    OSSafeReleaseNULL(resource);
    OSSafeReleaseNULL(match);
    return device;
}

void releaseInputs() {
    uint8_t keyboard[WN8030_KEYBOARD_REPORT], consumer[WN8030_CONSUMER_REPORT], touchpad[WN8030_TOUCHPAD_REPORT];
    wn8030_release_reports(keyboard, consumer, touchpad);
    gKb->fnHeld = 0;
    gKb->micKeyDown = false;
    IOService *hid = gKb->hid;
    if (!hid) return;
    sheng_keyboard_cover_input(hid, keyboard, sizeof keyboard);
    sheng_keyboard_cover_input(hid, consumer, sizeof consumer);
    sheng_keyboard_cover_input(hid, touchpad, sizeof touchpad);
}

// The controller's side of the input state: touchpad reports, indicator LEDs and the backlight.
bool applyInputState() {
    Keyboard *kb = gKb;
    if (!kb->attached) return true;
    const bool on = kb->inputEnabled;
    const uint8_t caps = on && kb->caps ? WN8030_LED_CAPS_ON : WN8030_LED_CAPS_OFF;
    const uint8_t mic = on && kb->mic ? WN8030_LED_MIC_ON : WN8030_LED_MIC_OFF;
    return sendIfChanged(WN8030_CMD_TOUCHPAD, on, kb->appliedTouchpad) &&
        sendIfChanged(WN8030_CMD_INDICATOR, caps, kb->appliedCaps) &&
        ((on && kb->micKeyDown) || sendIfChanged(WN8030_CMD_INDICATOR, mic, kb->appliedMic)) &&
        sendIfChanged(WN8030_CMD_BACKLIGHT, kb->backlightIdle.level(on, kb->backlight), kb->appliedBacklight);
}

void publishCover() {
    Keyboard *kb = gKb;
    kb->hid = createHid();
    if (kb->hid) {
        kb->hidRetry = 0;
        sheng_keyboard_cover_enable(kb->hid, kb->inputEnabled);
    } else {
        kb->hidRetry = nowMs() + 2000;
        bump(8, 1 << 24);
    }
    if (kb->hid) IOLog("UKE KBD: attached enabled=%u lid=%u folded=%u\n",
                       kb->inputEnabled, kb->lid, kb->tablet);
}

void publishLid(bool closed) {
    Keyboard *kb = gKb;
    const bool changed = __atomic_exchange_n(&gCoverClosed, closed, __ATOMIC_ACQ_REL) != closed;
    if (!kb->coverSensor || (!changed && kb->coverSensorReported)) return;
    kb->coverSensorReported = uke_cover_sensor_publish(kb->coverSensor, closed);
    IOLog("UKE KBD: Smart Cover closed=%u report=%u\n", closed, kb->coverSensorReported);
}

void attachCover() {
    Keyboard *kb = gKb;
    kb->attached = true;
    invalidateOutput();
    kb->caps = false;
    __atomic_store_n(&kb->capsWanted, 0, __ATOMIC_RELEASE);
    kb->service.statePending = true;
    kb->backlightIdle.activity(nowMs(), kb->attached && kb->inputEnabled, kb->backlight);
    publishCover();
    kb->service.powerDue = nowMs() + KeyboardService::followupPowerMs;
    kb->service.outputDue = 0;
    native_keyboard_stats[8] = (native_keyboard_stats[8] & ~0xff) + 0x100 + 1;
    publishLid(kb->lid);
}

void detachCover() {
    Keyboard *kb = gKb;
    kb->authentication.reset();
    releaseInputs();
    kb->attached = false;
    kb->backlightIdle.sync(nowMs(), false, 0);
    publishLid(false);
    kb->service.statePending = false;
    kb->service.powerDue = UINT64_MAX;
    kb->hidRetry = 0;
    if (IOService *hid = kb->hid) {
        kb->hid = nullptr;
        hid->terminate();
        hid->release();
    }
    native_keyboard_stats[8] = native_keyboard_stats[8] & ~0xff;
    IOLog("UKE KBD: detached\n");
}

void readHall(bool immediate = true) {
    Keyboard *kb = gKb;
    const uint8_t sample = (!level(PinLid) ? 1 : 0) | (!level(PinTablet) ? 2 : 0);
    const bool stable = kb->lastHallSample == sample;
    kb->lastHallSample = sample;
    if (!immediate && !stable) return;
    if (kb->lid != !!(sample & 1u) || kb->tablet != !!(sample & 2u))
        IOLog("UKE KBD: hall lid=%u folded=%u attached=%u\n", !!(sample & 1u), !!(sample & 2u), kb->attached);
    kb->lid = sample & 1u;
    kb->tablet = sample & 2u;
    native_keyboard_stats[9] = (native_keyboard_stats[9] & ~3) | (kb->lid ? 1 : 0) | (kb->tablet ? 2 : 0);
    const bool enabled = !kb->lid && !kb->tablet;
    if (enabled != kb->inputEnabled) {
        kb->inputEnabled = enabled;
        native_keyboard_stats[10] = enabled;
        if (!enabled) releaseInputs();
        if (kb->hid) sheng_keyboard_cover_enable(kb->hid, enabled);
        if (enabled) kb->backlightIdle.activity(nowMs(), kb->attached && enabled, kb->backlight);
        else kb->backlightIdle.sync(nowMs(), false, kb->backlight);
        kb->service.statePending = true;
        kb->service.powerDue = kb->attached && enabled ? nowMs() : UINT64_MAX;
    }
    publishLid(kb->attached && kb->lid);
}

struct KeyboardAuthIO {
    uint64_t now() const {return nowMs();}
    bool attached() const {return gKb->attached && gKb->inputEnabled;}
    bool send(uint8_t command, const uint8_t *payload, unsigned length) const {
        uint8_t out[1 + WN8030_COMMAND_BYTES];
        const unsigned n = wn8030_auth_command(out, command, payload, length);
        const bool ok = n && writeBuffer(out, n);
        bzero(out, sizeof out); return ok;
    }
    bool random(uint8_t *out, unsigned n) const {return uke_keyboard_auth_random(out, n);}
    bool submit(uint32_t generation, const uint8_t *uid, const uint8_t *meta,
                const uint8_t *challenge, const uint8_t *token, const uint8_t *peer) const {
        return uke_keyboard_auth_submit(generation, uid, meta, challenge, token, peer);
    }
    int result(uint32_t generation, uint8_t *token, bool *mutual) const {
        return uke_keyboard_auth_result(generation, token, mutual);
    }
    void status(unsigned phase, unsigned error) const {
        IOLog("UKE KBD AUTH: phase=%u error=%u attempt=%u\n", phase, error, gKb->authentication.attempts);
    }
};

void handleReport(const Wn8030Frame &f, bool acceptInput) {
    Keyboard *kb = gKb;
    KeyboardAuthIO auth;
    kb->authentication.report(auth, f);
    switch (f.kind) {
    case Wn8030Keyboard: case Wn8030Consumer: case Wn8030Touchpad:
        if (kb->diagnostic) ++kb->diagnosticKinds[f.kind == Wn8030Keyboard ? 0 : f.kind == Wn8030Consumer ? 1 : 2];
        if (acceptInput && kb->hid && kb->inputEnabled) {
            const uint8_t *report = f.report;
            uint8_t keyboard[WN8030_KEYBOARD_REPORT];
            uint8_t touchpad[WN8030_TOUCHPAD_REPORT];
            if (f.kind == Wn8030Keyboard) {
                bool micKey = false;
                for (unsigned i = 3; i < WN8030_KEYBOARD_REPORT; ++i) micKey |= f.report[i] == 0x6f;
                if (kb->micKeyDown && !micKey) kb->service.statePending = true;
                kb->micKeyDown = micKey;
                wn8030_keyboard_report(&kb->fnHeld, f.report, keyboard);
                report = keyboard;
            }
            if (f.kind == Wn8030Touchpad) {
                for (uint32_t i = 0; i < WN8030_TOUCHPAD_FINGERS; ++i) {
                    const uint8_t *finger = f.report + 2 + 6 * i;
                    if (!(finger[0] & 1u)) continue;
                    const int32_t x = finger[2] | finger[3] << 8, y = finger[4] | finger[5] << 8;
                    volatile int32_t *r = native_keyboard_touch_range;
                    if (r[0] < 0 || x < r[0]) r[0] = x;
                    if (x > r[1]) r[1] = x;
                    if (r[2] < 0 || y < r[2]) r[2] = y;
                    if (y > r[3]) r[3] = y;
                }
                bump(16, (int32_t)wn8030_touchpad_report(f.report, touchpad));
                report = touchpad;
            }
            sheng_keyboard_cover_input(kb->hid, report, f.length);
            bump(7, f.kind == Wn8030Keyboard ? 1 : f.kind == Wn8030Consumer ? 0x100 : 0x10000);
            if (kb->backlightIdle.activity(nowMs(), kb->attached && kb->inputEnabled, kb->backlight)) {
                kb->service.statePending = true;
                kb->service.outputDue = 0;
            }
        }
        break;
    case Wn8030Attach:
        if (f.attached == 1 && !kb->attached) attachCover();
        else if (f.attached == 0 && kb->attached) detachCover();
        break;
    case Wn8030Accel:
        native_keyboard_accel[0] = f.x; native_keyboard_accel[1] = f.y; native_keyboard_accel[2] = f.z;
        native_keyboard_accel[3] = native_keyboard_accel[3] + 1;
        break;
    case Wn8030KeyboardSleep: {
        const bool asleep = f.value == 0;
        if (kb->reportedSleep == asleep) break;
        kb->reportedSleep = asleep;
        if (!asleep) {
            // Firmware may discard its touchpad/LED configuration in sleep.
            // Reapply desired state once per wake, including a zero backlight.
            invalidateOutput();
            kb->reportedSleep = false;
            kb->service.outputDue = 0;
            kb->service.statePending = kb->attached;
        }
        IOLog("UKE KBD: accessory sleep=%u raw=%u requested_backlight=%u\n",
              asleep, f.value, kb->backlight);
        break;
    }
    case Wn8030BacklightLevel:
        if (kb->reportedBacklight == f.value) break;
        kb->reportedBacklight = f.value;
        IOLog("UKE KBD: accessory backlight=%u requested=%u\n", f.value, kb->backlight);
        break;
    case Wn8030BacklightResult:
        if (f.value) IOLog("UKE KBD: accessory backlight command result=%u\n", f.value);
        break;
    case Wn8030AuthRequest: case Wn8030AuthInit: case Wn8030AuthChallenge:
        bump(15);
        break;
    case Wn8030Invalid: case Wn8030Mouse: break;
    default: if (kb->diagnostic) ++kb->diagnosticKinds[3]; bump(15, 0x10000); break;
    }
}

int handleFrame(bool acceptInput = true) {
    Keyboard *kb = gKb;
    if (!readFrame()) return -1;
    // A completed I2C read is not proof that the MCU supplied a report. Empty
    // background reads remain nonfatal in KeyboardService; asserted-ready
    // empty frames terminate a drain; only failed bus transfers count as NACK.
    if ((kb->frame[0] & 0x7fu) != 0x57 || !kb->frame[2]) {
        if (kb->diagnostic) {
            if ((kb->frame[0] & 0x7fu) != 0x57) ++kb->diagnosticBad;
            else ++kb->diagnosticEmpty;
        }
        return 0;
    }
    bump(6);
    unsigned cursor = 0;
    Wn8030Frame frame;
    for (;;) {
        const unsigned boundary = cursor < 3 ? 3 : cursor;
        if (!wn8030_next(kb->frame, &cursor, &frame)) {
            if (kb->diagnostic && boundary < WN8030_FRAME_BYTES && kb->frame[boundary]) {
                ++kb->telemetry.unknownBoundary;
                kb->telemetry.lastBoundary = boundary | uint32_t(kb->frame[boundary]) << 8;
            }
            break;
        }
        if (kb->diagnostic) kb->telemetry.observe(frame, nowMs());
        handleReport(frame, acceptInput);
    }
    return true;
}

bool recoverController() {
    Keyboard *kb = gKb;
    releaseInputs();
    IOLog("UKE KBD: controller recovery fifo_failures=%u bus=0x%x\n",
          kb->service.readFailures, native_keyboard_stats[13]);
    if (!setupClocks()) return false;
    const IOInterruptState state = IOSimpleLockLockDisableInterrupt(kb->busLock);
    wr32(kb->se.va, GENI_M_IRQ_EN, 0);
    wr32(kb->se.va, GENI_TX_WATERMARK, 0);
    if (mainCommandActive()) wr32(kb->se.va, GENI_M_CMD_CTRL, GENI_CMD_CTRL_ABORT);
    IOSimpleLockUnlockEnableInterrupt(kb->busLock, state);
    for (unsigned i = 0; i < 20 && mainCommandActive(); ++i) IOSleep(1);
    if (!setupBus()) return false;
    if (handleFrame() > 0) {
        IOLog("UKE KBD: GENI recovered with running MCU\n");
    } else if (!startController()) {
        return false;
    }
    invalidateOutput();
    bump(18);
    stage(7);
    return true;
}

struct KeyboardIO {
    uint64_t now() const {return nowMs();}
    uint32_t irqs() const {return __atomic_load_n(&gKb->mcuIrqs, __ATOMIC_ACQUIRE);}
    bool attached() const {return gKb->attached;}
    int read() const {return handleFrame();}
    void consumed(uint32_t seen) const {native_keyboard_stats[5] = (int32_t)seen;}
    void power() const {if (gKb->attached && gKb->inputEnabled) control(WN8030_CMD_KEYBOARD_POWER, 1);}
    bool apply() const {return applyInputState();}
    void release() const {releaseInputs();}
    bool recover() const {return recoverController();}
};

void notePowerChange() {
    Keyboard *kb = gKb;
    const uint32_t sequence = __atomic_load_n(&gPowerEvents, __ATOMIC_ACQUIRE);
    if (sequence == kb->powerSeen) return;
    kb->powerSeen = sequence;
    kb->asleep = __atomic_load_n(&gSystemAsleep, __ATOMIC_ACQUIRE);
    native_keyboard_stats[20] = kb->asleep;
    if (kb->asleep) {
        releaseInputs();
        setControllerAwake(false);
        return;
    }

    releaseInputs();
    setControllerAwake(true);
    IOSleep(25);
    readHall();
    invalidateOutput();
    kb->service.readDue = kb->service.outputDue = 0;
    kb->service.powerDue = kb->attached ? nowMs() : UINT64_MAX;
    kb->service.pollDue = nowMs() + KeyboardService::pollMs;
    kb->service.statePending = kb->attached;
    if (kb->service.recovering) kb->service.recoveryDue = nowMs();
    else {
        // The first wake frame may contain stale input. Preserve any
        // attachment update while letting the next frame carry fresh input.
        const uint32_t irqs = __atomic_load_n(&kb->mcuIrqs, __ATOMIC_ACQUIRE);
        if (handleFrame(false) > 0 && kb->service.seen != irqs) ++kb->service.seen;
    }
}

// Bounded passive telemetry. No key usages, contact coordinates or buffer
// contents are emitted, and this function never sends controller commands.
void keyboardDiagnostic() {
    Keyboard *kb = gKb;
    if (!kb->diagnostic || nowMs() < kb->diagnosticDue) return;
    kb->diagnosticDue = nowMs() + 5000;
    IOLog("UKE KBD STATE: irq=%u/%u pin=%u status=%u awake=%u cfg=%x flags=%u%u%u%u bus=%x reads=%u empty=%u bad=%u head=%02x/%02x types=%u/%u/%u/%u output=%u light=%u/%u/%u rec=%u\n",
          kb->service.seen, __atomic_load_n(&kb->mcuIrqs, __ATOMIC_ACQUIRE),
          level(PinIrq), level(PinStatus), level(PinSleep), rd32(pin(PinIrq), kIntrCfg),
          kb->attached, kb->inputEnabled, kb->lid, kb->tablet,
          native_keyboard_stats[13], native_keyboard_stats[6], kb->diagnosticEmpty, kb->diagnosticBad,
          kb->frame[0], kb->frame[2], kb->diagnosticKinds[0], kb->diagnosticKinds[1],
          kb->diagnosticKinds[2], kb->diagnosticKinds[3],
          __atomic_load_n(&kb->outputRequests, __ATOMIC_ACQUIRE),
          kb->backlight, kb->appliedBacklight, kb->reportedBacklight, native_keyboard_stats[18]);
    IOLog("UKE KBD PATH: hid=%u/%u err=%x power=%u recovering=%u phase=%u active=%x mirq=%x rx=%x engine_irqs=%u\n",
          native_keyboard_hid_stats[1], native_keyboard_hid_stats[2], native_keyboard_hid_stats[5],
          kb->asleep, kb->service.recovering, kb->bus.phase,
          rd32(kb->se.va, 0x40), rd32(kb->se.va, GENI_M_IRQ_STATUS),
          rd32(kb->se.va, GENI_RX_FIFO_STATUS), native_keyboard_stats[12]);
    KeyboardTelemetry &t = kb->telemetry;
    IOLog("UKE KBD PROTOCOL: auth=%u/%u/%u reason=%u other=%x accel=%u mouse=%u attach=%u key_s=%x mv=%u uart=%x ppm=%x ocp=%u result=%u/%x/%u errors=%u/%x/%u boundary=%u/%x overflow=%u input_ms=%llu\n",
          t.authRequests, t.authInit, t.authChallenge, t.authReason, native_keyboard_stats[15],
          t.kinds[Wn8030Accel], t.kinds[Wn8030Mouse], t.attachCount, t.attachState, t.attachMv, t.attachUart,
          t.attachPpm, t.attachOcp, t.resultCount, t.resultCommand, t.resultStatus,
          t.resultErrors, t.resultErrorCommand, t.resultErrorStatus,
          t.unknownBoundary, t.lastBoundary, t.overflow, t.lastInputMs);
    for (unsigned i = 0; i < t.used; ++i) {
        auto &v = t.vendors[i];
        if (v.count == v.emitted) continue;
        v.emitted = v.count;
        IOLog("UKE KBD VENDOR: id=%02x route=%04x cmd=%02x len=%u count=%u\n",
              unsigned(v.key & 255), unsigned((v.key >> 8) & 65535), unsigned((v.key >> 24) & 255), unsigned(v.key >> 32), v.count);
    }
}

void serve() {
    Keyboard *kb = gKb;
    KeyboardIO io;
    kb->hallPoll = nowMs() + kHallPollMs;
    kb->service.pollDue = nowMs();
    for (;;) {
        const bool wasAsleep = kb->asleep;
        notePowerChange();
        if (wasAsleep && !kb->asleep)
            kb->backlightIdle.activity(nowMs(), kb->attached && kb->inputEnabled, kb->backlight);
        if (kb->asleep) {
            assert_wait((event_t)&gWake, THREAD_UNINT);
            if (kb->powerSeen != __atomic_load_n(&gPowerEvents, __ATOMIC_ACQUIRE))
                clear_wait(current_thread(), THREAD_AWAKENED);
            else thread_block(THREAD_CONTINUE_NULL);
            continue;
        }
        if (!kb->gpioInterrupt) tlmmIrq(nullptr);
        const uint64_t now = nowMs();
        if (now >= kb->hallPoll) {
            readHall(false);
            kb->hallPoll = nowMs() + kHallPollMs;
        }
        const uint32_t requests = __atomic_load_n(&kb->outputRequests, __ATOMIC_ACQUIRE);
        if (requests != kb->outputSeen) {
            kb->outputSeen = requests;
            const uint32_t blReq = __atomic_load_n(&kb->backlightRequests, __ATOMIC_ACQUIRE);
            kb->caps = __atomic_load_n(&kb->capsWanted, __ATOMIC_ACQUIRE) != 0;
            kb->mic = __atomic_load_n(&kb->micWanted, __ATOMIC_ACQUIRE) != 0;
            kb->backlight = __atomic_load_n(&kb->backlightWanted, __ATOMIC_ACQUIRE);
            if (blReq != kb->backlightSeen) {
                kb->backlightSeen = blReq;
                if (kb->backlight > 0) kb->backlightIdle.activity(now, kb->attached && kb->inputEnabled, kb->backlight);
                else kb->backlightIdle.sync(now, kb->attached && kb->inputEnabled, 0);
            }
            kb->service.statePending = kb->attached;
            kb->service.outputDue = 0;
        }
        if (kb->backlightIdle.expire(now, kb->attached && kb->inputEnabled, kb->backlight)) {
            kb->service.statePending = true;
            kb->service.outputDue = 0;
        }
        kb->service.step(io);
        KeyboardAuthIO auth;
        kb->authentication.step(auth);
        keyboardDiagnostic();
        if (kb->hidRetry && nowMs() >= kb->hidRetry) publishCover();
        const uint64_t next = kb->service.deadline(nowMs(), io.irqs());
        uint64_t due = next < kb->hallPoll ? next : kb->hallPoll;
        const uint64_t current = nowMs();
        const uint64_t idleDue = kb->backlightIdle.deadline(current);
        if (idleDue < due) due = idleDue;
        if (!kb->gpioInterrupt && due > current + kGpioPollMs) due = current + kGpioPollMs;
        if (kb->hidRetry && kb->hidRetry < due) due = kb->hidRetry;
        assert_wait_deadline((event_t)&gWake, THREAD_UNINT, deadlineMs(due > current ? (uint32_t)(due - current) : 1));
        const uint64_t check = nowMs();
        if (kb->service.deadline(check, io.irqs()) <= check ||
            kb->backlightIdle.deadline(check) <= check ||
            kb->outputSeen != __atomic_load_n(&kb->outputRequests, __ATOMIC_ACQUIRE) ||
            kb->powerSeen != __atomic_load_n(&gPowerEvents, __ATOMIC_ACQUIRE))
            clear_wait(current_thread(), THREAD_AWAKENED);
        else thread_block(THREAD_CONTINUE_NULL);
    }
}

void keyboardThread(void *, wait_result_t) {
    thread_set_thread_name(current_thread(), "keyboard");
    Keyboard *kb = gKb;
    stage(1);
    if (!setupPins()) return;
    const bool sensorPersonality = registerCoverSensorPersonality();
    if (sensorPersonality) kb->coverSensor = createHid(true);
    IOLog("UKE KBD: Smart Cover personality=%u sensor=%u\n", sensorPersonality, kb->coverSensor != nullptr);
    readHall();
    stage(2);
    if (!setupRails()) return;
    IOSleep(20);
    stage(3);
    if (!setupClocks() || !setupBus()) return;
    stage(4);
    setupInterrupts();
    readHall();
    sheng_keyboard_cover_output_sink(ledRequest, nullptr);
    sheng_keyboard_cover_backlight_sink(backlightRequest, nullptr);
    sheng_keyboard_cover_mic_mute_sink(micMuteRequest, nullptr);
    stage(5);
    if (startController()) stage(7);
    else {
        kb->service.recovering = true;
        kb->service.recoveryDue = nowMs() + 1000;
    }
    serve();
}
}  // namespace

extern "C" bool uke_keyboard_lid_closed(void) {
    return __atomic_load_n(&gCoverClosed, __ATOMIC_ACQUIRE);
}

extern "C" bool uke_keyboard_lid_opened(void) {
    const uintptr_t gpio = __atomic_load_n(&gLidGpio, __ATOMIC_ACQUIRE);
    return gpio && uke_keyboard_lid_closed() && (rd32(gpio, kIo) & 1u);
}

extern "C" void uke_sleep_keyboard(unsigned message) {
    bool asleep;
    switch (message) {
    case kIOMessageSystemWillSleep: asleep = true; break;
    case kIOMessageSystemHasPoweredOn:
    case kIOMessageSystemWillNotSleep: asleep = false; break;
    default: return;
    }
    if (__atomic_exchange_n(&gSystemAsleep, asleep, __ATOMIC_ACQ_REL) == asleep) return;
    __atomic_fetch_add(&gPowerEvents, 1, __ATOMIC_RELEASE);
    thread_wakeup((event_t)&gWake);
}

extern "C" void uke_keyboard_probe(void) {
    unsigned enabled = 0;
    if (!PE_parse_boot_argn("keyboard", &enabled, sizeof enabled) || enabled != 1 || gKb) return;
    Keyboard *kb = static_cast<Keyboard *>(IOMallocType(Keyboard));
    if (!kb) {fail(8, -12); return;}
    bzero(kb, sizeof *kb);
    kb->service = {};
    kb->backlightIdle = {};
    uint32_t idleMs = KeyboardBacklightIdle::defaultTimeoutMs;
    if (PE_parse_boot_argn("keyboard-backlight-idle-ms", &idleMs, sizeof idleMs))
        kb->backlightIdle.timeoutMs = idleMs;
    kb->busLock = IOSimpleLockAlloc();
    if (!kb->busLock) {IOFreeType(kb, Keyboard); fail(8, -12); return;}
    unsigned backlight = 0;
    PE_parse_boot_argn("keyboard-backlight", &backlight, sizeof backlight);
    kb->backlight = static_cast<uint8_t>(backlight > WN8030_BACKLIGHT_MAX ? WN8030_BACKLIGHT_MAX : backlight);
    kb->backlightWanted = kb->backlight;
    unsigned diagnostic = 0;
    PE_parse_boot_argn("kbd-diag", &diagnostic, sizeof diagnostic);
    kb->diagnostic = diagnostic == 1;
    gKb = kb;
    thread_t thread = nullptr;
    if (kernel_thread_start(keyboardThread, nullptr, &thread) == KERN_SUCCESS) thread_deallocate(thread);
    else {
        gKb = nullptr;
        IOSimpleLockFree(kb->busLock);
        IOFreeType(kb, Keyboard);
        fail(8, -12);
    }
}
