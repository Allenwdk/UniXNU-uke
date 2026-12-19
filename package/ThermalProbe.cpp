// SPDX-License-Identifier: BSD-2-Clause-Patent
// Read-only SM7675 (cliffs / uke) TSENS v2 temperature probe, enabled by default (`thermal=0` disables;
// `thermal-ms=<n>` overrides the default 250 ms polling interval).
// Feeds real SoC die temperatures + LMh pending flags into CpuFreqProbe via sheng_thermal_boost_snapshot()
// and into ThermalLevel (AppleSMCSensorDispatcher mTPL) for macOS thermalmonitord.
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IODeviceMemory.h>
#include <kern/thread.h>
#include <kern/clock.h>
#include <mach/mach_time.h>
#include <pexpert/pexpert.h>
#include "ThermalProbe.h"
#include "CpuFreqSnapshot.h"

extern "C" {
volatile uint32_t native_thermal_info[9];
volatile int32_t native_thermal_mc[THERMAL_CONTROLLERS][THERMAL_SENSORS];
volatile uint32_t native_thermal_over[THERMAL_CONTROLLERS];
volatile int32_t native_thermal_now[THERMAL_GROUPS], native_thermal_peak[THERMAL_GROUPS];
volatile uint32_t native_thermal_lmh[3][8];
volatile int32_t native_thermal_limit[3][8];
uint64_t sheng_cpu_idle_mach(int cpu);
void sheng_thermal_probe(void);
void sheng_thermal_sample(void);
bool sheng_thermal_boost_snapshot(ShengThermalBoostSnapshot *out);
unsigned sheng_thermal_row(unsigned index, char *row, unsigned size);
}

namespace {
constexpr uint64_t kDomainBase[3] = {0x17d91000, 0x17d92000, 0x17d93000};
constexpr unsigned kDomainFirstCpu[3] = {0, 3, 7}, kDomainCpus[3] = {3, 4, 1};
constexpr unsigned kCpus = 8;
constexpr uint32_t kRegEnable = 0x0, kRegDomainState = 0x20, kRegDcvsCtrl = 0xb0, kRegFreqLut = 0x100, kRegPerfState = 0x320;
constexpr uint32_t kRegNearIntrClr[3] = {0x300, 0x304, 0x30c};
constexpr unsigned kLutEntries = 40;
constexpr uint32_t kXoKHz = 19200;
// SM7675 GICD at 0x17100000; dcvsh0..2 = SPI 30, 31, 19 (INTIDs 62, 63, 51 -> GICD_ISPENDR1 bits 30, 31, 19).
constexpr uint64_t kGicd = 0x17100000;
constexpr uint32_t kGicdIspendr1 = 0x204;
constexpr unsigned kLimitSpi[3] = {30, 31, 19};

struct Window {IOMemoryMap *map; volatile uint32_t *va;};
Window gTm[THERMAL_CONTROLLERS], gSrot[THERMAL_CONTROLLERS], gDomain[3], gGicd;
uint32_t gCtrl[THERMAL_CONTROLLERS];
bool gReady;
volatile uint8_t gBusy;
unsigned gPeriodMs = 250;
uint64_t gLastAbs, gLastIdle[kCpus];
thermal_limit gLimit[3];
IOLock *gSnapLock;
ShengThermalBoostSnapshot gBoostSnap;

bool mapWindow(Window &w, uint64_t base) {
    IODeviceMemory *memory = IODeviceMemory::withRange(base, THERMAL_WINDOW);
    w.map = memory ? memory->map(kIOMapAnywhere | kIOMapInhibitCache) : nullptr;
    if (memory) memory->release();
    w.va = w.map ? reinterpret_cast<volatile uint32_t *>(w.map->getVirtualAddress()) : nullptr;
    return w.va != nullptr;
}
uint32_t rd(const Window &w, uint32_t offset) {return w.va[offset / 4];}

void sampleSensors() {
    int32_t mc[THERMAL_CONTROLLERS][THERMAL_SENSORS];
    for (unsigned c = 0; c < THERMAL_CONTROLLERS; ++c) {
        uint32_t upper = 0, critical = 0;
        for (unsigned s = 0; s < THERMAL_SENSORS; ++s) {
            mc[c][s] = THERMAL_NONE;
            if (s >= thermal_sensor_count[c] || !thermal_sensor_enabled(gCtrl[c], s)) continue;
            uint32_t status[THERMAL_READ_TRIES];
            unsigned reads = 0;
            do status[reads] = rd(gTm[c], THERMAL_TM_STATUS + 4 * s);
            while (!(status[reads++] & THERMAL_STATUS_VALID) && reads < THERMAL_READ_TRIES);
            int32_t value = THERMAL_NONE;
            if (thermal_pick(status, reads, &value)) mc[c][s] = value;
            native_thermal_mc[c][s] = mc[c][s];
            const uint32_t flags = (status[reads - 1] >> THERMAL_STATUS_FLAGS_SHIFT) & THERMAL_STATUS_FLAGS_MASK;
            if (flags & 4) upper |= 1u << s;
            if (flags & 0x18) critical |= 1u << s;
        }
        native_thermal_over[c] = upper | (critical << 16);
    }
    int32_t now[THERMAL_GROUPS];
    thermal_groups(mc, now);
    for (unsigned g = 0; g < THERMAL_GROUPS; ++g) {
        native_thermal_now[g] = now[g];
        if (now[g] != THERMAL_NONE && (native_thermal_peak[g] == THERMAL_NONE || now[g] > native_thermal_peak[g]))
            native_thermal_peak[g] = now[g];
    }
}

bool busyShares(unsigned busy[3]) {
    const uint64_t t = mach_absolute_time(), dt = t - gLastAbs;
    const bool measured = gLastAbs != 0 && dt != 0;
    gLastAbs = t;
    for (unsigned d = 0; d < 3; ++d) {
        busy[d] = 0;
        for (unsigned c = kDomainFirstCpu[d]; c < kDomainFirstCpu[d] + kDomainCpus[d]; ++c) {
            const uint64_t idle = sheng_cpu_idle_mach((int)c), spent = idle - gLastIdle[c];
            gLastIdle[c] = idle;
            if (!measured) continue;
            const unsigned share = spent >= dt ? 0 : (unsigned)(1000 - spent * 1000 / dt);
            if (share > busy[d]) busy[d] = share;
        }
    }
    return measured;
}

void sampleDomains() {
    unsigned busy[3] = {0, 0, 0};
    const bool measured = busyShares(busy);
    const uint32_t pending = gGicd.va ? rd(gGicd, kGicdIspendr1) : 0;
    for (unsigned d = 0; d < 3; ++d) {
        const Window &w = gDomain[d];
        if (!w.va) continue;
        const uint32_t enable = rd(w, kRegEnable) & 1, ctrl = rd(w, kRegDcvsCtrl);
        const uint32_t running = (rd(w, kRegDomainState) & 0xff) * kXoKHz;
        uint32_t voted = 0;
        const unsigned rows = (ctrl & 1) ? kDomainCpus[d] : 1;
        for (unsigned i = 0; i < rows; ++i) {
            const uint32_t level = rd(w, kRegPerfState + 4 * i);
            if (level >= kLutEntries) continue;
            const uint32_t khz = thermal_lut_khz(rd(w, kRegFreqLut + 4 * level));
            if (khz > voted) voted = khz;
        }
        native_thermal_lmh[d][0] = running;
        native_thermal_lmh[d][1] = voted;
        native_thermal_lmh[d][2] = enable;
        native_thermal_lmh[d][3] = ctrl;
        for (unsigned i = 0; i < 3; ++i) native_thermal_lmh[d][4 + i] = rd(w, kRegNearIntrClr[i]);
        native_thermal_lmh[d][7] = gGicd.va ? ((pending >> kLimitSpi[d]) & 1u) : 2u;
        if (!enable || !measured) continue;
        thermal_limit &l = gLimit[d];
        thermal_limit_add(&l, busy[d], running, voted, native_thermal_now[THERMAL_GROUP_CPU_D0 + d]);
        native_thermal_limit[d][0] = (int32_t)l.busy;
        native_thermal_limit[d][1] = (int32_t)l.limited;
        native_thermal_limit[d][2] = l.limited_min;
        native_thermal_limit[d][3] = thermal_limit_limited_mean(&l);
        native_thermal_limit[d][4] = l.limited_max;
        native_thermal_limit[d][5] = thermal_limit_free_mean(&l);
        native_thermal_limit[d][6] = l.free_max;
        native_thermal_limit[d][7] = (int32_t)l.lowest_khz;
    }
}

void publishBoostSnapshot(uint32_t count) {
    uint64_t nowNs = 0;
    absolutetime_to_nanoseconds(mach_absolute_time(), &nowNs);
    ShengThermalBoostSnapshot snap = {};
    snap.sample_ns = nowNs;
    snap.period_ms = gPeriodMs ? gPeriodMs : 250u;
    snap.sample_count = count;
    snap.over_any = (native_thermal_over[0] | native_thermal_over[1] | native_thermal_over[2]) != 0 ? 1u : 0u;
    for (unsigned d = 0; d < 3; ++d) {
        snap.cpu_mc[d] = native_thermal_now[THERMAL_GROUP_CPU_D0 + d];
        snap.lmh_pending[d] = native_thermal_lmh[d][7];
    }
    if (gSnapLock) {
        IOLockLock(gSnapLock);
        gBoostSnap = snap;
        IOLockUnlock(gSnapLock);
    }
}

void samplerThread(void *, wait_result_t) {
    thread_set_thread_name(current_thread(), "uke thermal");
    for (;;) {
        IOSleep(gPeriodMs);
        sheng_thermal_sample();
    }
}
}  // namespace

extern "C" void sheng_thermal_sample(void) {
    if (!gReady || __atomic_exchange_n(&gBusy, 1, __ATOMIC_ACQ_REL)) return;
    sampleSensors();
    sampleDomains();
    const uint32_t count = native_thermal_info[1] + 1;
    native_thermal_info[1] = count;
    native_thermal_info[0] = 2;
    publishBoostSnapshot(count);
    __atomic_store_n(&gBusy, 0, __ATOMIC_RELEASE);
}

extern "C" bool sheng_thermal_boost_snapshot(ShengThermalBoostSnapshot *out) {
    if (!out || !gReady || !gSnapLock) return false;
    IOLockLock(gSnapLock);
    *out = gBoostSnap;
    IOLockUnlock(gSnapLock);
    return out->sample_count != 0;
}

extern "C" void sheng_thermal_probe(void) {
    unsigned mode = 1, periodMs = 250;
    PE_parse_boot_argn("thermal", &mode, sizeof mode);
    PE_parse_boot_argn("thermal-ms", &periodMs, sizeof periodMs);
    native_thermal_info[2] = (mode & 0xff) | ((periodMs & 0xffffff) << 8);
    if (mode != 1 || gReady) return;
    gSnapLock = IOLockAlloc();
    if (!gSnapLock) return;
    for (unsigned c = 0; c < THERMAL_CONTROLLERS; ++c) {
        if (!mapWindow(gTm[c], thermal_tm_base[c])) {native_thermal_info[0] = 0x10 + c; return;}
        if (!mapWindow(gSrot[c], thermal_srot_base[c])) {native_thermal_info[0] = 0x13 + c; return;}
        native_thermal_info[3 + c] = rd(gSrot[c], THERMAL_SROT_VERSION);
        gCtrl[c] = rd(gSrot[c], THERMAL_SROT_CTRL);
        native_thermal_info[6 + c] = gCtrl[c];
        for (unsigned s = 0; s < THERMAL_SENSORS; ++s) native_thermal_mc[c][s] = THERMAL_NONE;
    }
    for (unsigned g = 0; g < THERMAL_GROUPS; ++g) {
        native_thermal_now[g] = THERMAL_NONE;
        native_thermal_peak[g] = THERMAL_NONE;
    }
    for (unsigned d = 0; d < 3; ++d) {
        mapWindow(gDomain[d], kDomainBase[d]);
        thermal_limit_init(&gLimit[d]);
        for (unsigned i = 2; i < 7; ++i) native_thermal_limit[d][i] = THERMAL_NONE;
    }
    mapWindow(gGicd, kGicd);
    native_thermal_info[0] = 1;
    gPeriodMs = periodMs ? (periodMs < 50 ? 50 : periodMs) : 250;
    gReady = true;
    sheng_thermal_sample();
    char row[256] = {};
    sheng_thermal_row(0, row, sizeof row);
    IOLog("UKE THERMAL: ready ver=%x/%x/%x ctrl=%x/%x/%x %s\n",
          native_thermal_info[3], native_thermal_info[4], native_thermal_info[5],
          native_thermal_info[6], native_thermal_info[7], native_thermal_info[8], row);
    if (periodMs) {
        thread_t thread = nullptr;
        if (kernel_thread_start(samplerThread, nullptr, &thread) == KERN_SUCCESS) thread_deallocate(thread);
    }
}

extern "C" unsigned sheng_thermal_row(unsigned index, char *row, unsigned size) {
    if (!gReady || !row || size < 2) return 0;
    if (index == 0) {
        int32_t now[THERMAL_GROUPS], peak[THERMAL_GROUPS];
        for (unsigned g = 0; g < THERMAL_GROUPS; ++g) {now[g] = native_thermal_now[g]; peak[g] = native_thermal_peak[g];}
        return thermal_row_groups(row, size, native_thermal_info[1], now, peak);
    }
    return 0;
}
