/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Stage-two Uke (SM7675) 4x FS19xx speaker playback + ShengAudio service.
 * Drives TDM-LPAIF_VA-RX-PRIMARY (4x32-bit slots @ 48 kHz, 4 ch S16_LE) via
 * AudioReach APM and configures four FS19xx smart amplifiers on QUP1 SE3 I2C. */
#include <IOKit/IOLib.h>
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <kern/clock.h>
#include <kern/thread.h>
#include <libkern/c++/OSSharedPtr.h>
#include <pexpert/pexpert.h>
#include <libkern/c++/OSMetaClass.h>
#include <mach/kmod.h>
#include "UkeUsbBoard.h"
#include "SmmuBypass.h"
#include "ShengAdsp.h"
#include "ShengGpr.h"
#include "ShengAudioReach.h"
#include "ShengAudioAbi.h"
#include "GeniI2c.h"
#include "QcomRpmh.h"
#include "UkeFs19xxPreset.h"

extern "C" {
volatile int32_t native_audio_probe_stats[8];
volatile int32_t native_mic_stats[16];
volatile int32_t native_mic_capture[8];
void native_audio_service_static_init(void) __asm__("__GLOBAL__sub_I_ShengAudioService.cpp");
void sheng_audio_service_start(void);
extern kmod_info_t g_kernel_kmod_info;
}

namespace {
constexpr uint32_t kPort = 0x2001u;
constexpr uint32_t kRate = SHENG_AUDIO_RATE;
constexpr uint32_t kPeriodFrames = SHENG_AUDIO_PERIOD_FRAMES;
constexpr uint32_t kDspChannels = 4u;
constexpr uint32_t kPeriodBytes = kPeriodFrames * kDspChannels * 2u;
constexpr uint32_t kCapOffset = 32768u; /* Second half of 64 KiB DMA buffer (playback uses 8*3840=30720 B) */
constexpr uint32_t kCapBytes = kPeriodFrames * 2u; /* Mono 16-bit 48 kHz = 960 B */
constexpr uint32_t kCapSlots = 8u;
constexpr uint32_t kRingFrames = SHENG_AUDIO_RING_FRAMES;
constexpr uint32_t kLeadFrames = 14400u;
constexpr uint32_t kDmaSlots = 8u;
constexpr uint32_t kInFlight = 4u;
constexpr uint32_t kBufferBytes = 65536u;
constexpr uint64_t kLowBuffer = 0xd0000000ULL;
constexpr uint64_t kSmmuBase = 0x15000000ULL;
constexpr uint64_t kSmmuSize = 0x100000ULL;
constexpr uint64_t kLpassTlmm = 0x06e80000ULL;
constexpr uint64_t kTxMacro = 0x06ae0000ULL;
constexpr uint64_t kVaMacro = 0x06d44000ULL;
constexpr uint64_t kSwrTx = 0x06d30000ULL;
constexpr unsigned kResetGpio[4] = {30u, 149u, 124u, 123u};
constexpr uint8_t kAmpAddr[4] = {0x34u, 0x35u, 0x36u, 0x37u};
constexpr uint32_t kMicUp[2] = {AR_SG_MIC, AR_SG_CAPTURE};
constexpr uint32_t kMicDown[2] = {AR_SG_CAPTURE, AR_SG_MIC};

constexpr int16_t kSine[64] = {
    0, 392, 780, 1161, 1530, 1885, 2222, 2537, 2828, 3092, 3325, 3527, 3695, 3828, 3923, 3981,
    4000, 3981, 3923, 3828, 3695, 3527, 3325, 3092, 2828, 2537, 2222, 1885, 1530, 1161, 780, 392,
    0, -392, -780, -1161, -1530, -1885, -2222, -2537, -2828, -3092, -3325, -3527, -3695, -3828, -3923, -3981,
    -4000, -3981, -3923, -3828, -3695, -3527, -3325, -3092, -2828, -2537, -2222, -1885, -1530, -1161, -780, -392,
};

constexpr unsigned kReplySlots = 16u;
struct Reply { uint32_t bytes; uint8_t data[GPR_MAX_PACKET]; };

struct UkeAudio {
    Reply replies[kReplySlots];
    IOSimpleLock *lock = nullptr;
    ShengAdspChannel *channel = nullptr;
    unsigned head = 0, count = 0;
    volatile unsigned up = 0;
    uint32_t token = 1, handle = 0;
    IOMemoryMap *gccMap = nullptr, *seMap = nullptr, *tlmmMap = nullptr;
    IOMemoryMap *smmuMap = nullptr, *lowMap = nullptr, *lpiMap = nullptr;
    IOMemoryMap *vaMap = nullptr, *txMap = nullptr, *swrMap = nullptr;
    volatile uint32_t *gcc = nullptr, *se = nullptr, *tlmm = nullptr;
    volatile uint32_t *lpi = nullptr, *va = nullptr, *tx = nullptr, *swr = nullptr;
    GeniI2c i2c = {};
    uint8_t ampMask = 0;
    uint8_t swrId = 0, wcdDev = 0;
    uint64_t bufferPa = 0, dspAddr = 0;
    uint8_t *bufferVa = nullptr;
    OSSharedPtr<IOBufferMemoryDescriptor> control, outRing, inRing;
    ShengAudioControl *ctl = nullptr;
    int16_t *out = nullptr;
    int16_t *in = nullptr;
    uint32_t want = 0;
    bool running = false, tone = false, ready = false, unmuted = false;
    bool micReady = false, capturing = false;
    uint64_t next = 0, done = 0;
    uint32_t inFlight = 0;
    uint64_t capNext = 0, capDone = 0, capPos = 0;
    uint32_t capInFlight = 0;
} gAudio;

uint64_t nowMs() {
    uint64_t ns = 0;
    absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
    return ns / 1000000ULL;
}

uint64_t div128_64(uint64_t hi, uint64_t lo, uint64_t den) {
    if (!den) return 0;
    uint64_t rem = 0, quot = 0;
    for (int i = 127; i >= 0; --i) {
        const uint64_t bit = (i >= 64) ? ((hi >> (i - 64)) & 1ULL) : ((lo >> i) & 1ULL);
        const bool carry = (rem >> 63) != 0;
        rem = (rem << 1) | bit;
        if (carry || rem >= den) {
            rem -= den;
            if (i < 64) quot |= (1ULL << i);
        }
    }
    return quot;
}

uint64_t framesNow() {
    if (!gAudio.ctl || !gAudio.ctl->ticks_per_frame_q32) return 0;
    const uint64_t t = mach_absolute_time();
    if (t <= gAudio.ctl->out_anchor_host) return 0;
    const uint64_t dt = t - gAudio.ctl->out_anchor_host;
    return div128_64(dt >> 32, dt << 32, gAudio.ctl->ticks_per_frame_q32);
}

void cacheClean(const void *p, size_t len) {
    const uintptr_t a = reinterpret_cast<uintptr_t>(p) & ~63ULL;
    const uintptr_t e = reinterpret_cast<uintptr_t>(p) + len;
    for (uintptr_t x = a; x < e; x += 64) __asm__ volatile("dc cvac, %0" :: "r"(x) : "memory");
    __asm__ volatile("dsb sy" ::: "memory");
}

void cacheInvalidate(const void *p, size_t len) {
    const uintptr_t a = reinterpret_cast<uintptr_t>(p) & ~63ULL;
    const uintptr_t e = reinterpret_cast<uintptr_t>(p) + len;
    for (uintptr_t x = a; x < e; x += 64) __asm__ volatile("dc ivac, %0" :: "r"(x) : "memory");
    __asm__ volatile("dsb sy" ::: "memory");
}

volatile uint32_t *mapWin(uint64_t base, size_t len, IOMemoryMap *&m, IOOptionBits cache = kIOMapInhibitCache) {
    IODeviceMemory *mem = IODeviceMemory::withRange(base, len);
    m = mem ? mem->map(kIOMapAnywhere | cache) : nullptr;
    if (mem) mem->release();
    return m ? reinterpret_cast<volatile uint32_t *>(m->getVirtualAddress()) : nullptr;
}

uint32_t audioIoRead(void *ctx, uint32_t reg) { return reinterpret_cast<volatile uint32_t *>(ctx)[reg / 4]; }
void audioIoWrite(void *ctx, uint32_t reg, uint32_t val) {
    reinterpret_cast<volatile uint32_t *>(ctx)[reg / 4] = val;
    __asm__ volatile("dsb sy" ::: "memory");
}
uint32_t smmuRd(void *ctx, unsigned o) { return reinterpret_cast<volatile uint32_t *>(ctx)[o / 4]; }
void smmuWr(void *ctx, unsigned o, uint32_t v) {
    reinterpret_cast<volatile uint32_t *>(ctx)[o / 4] = v;
    __asm__ volatile("dsb sy" ::: "memory");
}

void setResetPin(unsigned gpio, int out) {
    if (!gAudio.tlmm) return;
    volatile uint32_t *p = gAudio.tlmm + (gpio * 4096u) / 4u;
    uint32_t cfg = (1u << 9) | 1u;
    if (p[0] & (1u << 11)) cfg |= (1u << 11) | (1u << 12);
    p[1] = out ? 2u : 0u;
    p[0] = cfg;
    __asm__ volatile("dsb sy" ::: "memory");
}

void geniDrain() {
    if (!geni_i2c_busy(&gAudio.i2c)) return;
    (void)geni_i2c_timeout(&gAudio.i2c);
    for (unsigned t = 0; t < 10 && geni_i2c_busy(&gAudio.i2c); ++t) { (void)geni_i2c_poll(&gAudio.i2c); IOSleep(1); }
    if (geni_i2c_busy(&gAudio.i2c)) (void)geni_i2c_timeout(&gAudio.i2c);
    if (geni_i2c_busy(&gAudio.i2c)) (void)geni_i2c_timeout(&gAudio.i2c);
}

bool fs19xxRead16(uint8_t addr, uint8_t reg, uint16_t &out) {
    gAudio.i2c.address = addr;
    uint8_t buf[2] = {};
    if (geni_i2c_start_read_buffer(&gAudio.i2c, &reg, 1, buf, 2) == 0) {
        for (unsigned t = 0; t < 25; ++t) {
            int st = geni_i2c_poll(&gAudio.i2c);
            if (st == GeniDone) { out = (uint16_t)(((uint16_t)buf[0] << 8) | buf[1]); return true; }
            if (st == GeniFailed) break;
            IOSleep(1);
        }
        geniDrain();
    }
    if (geni_i2c_start_read_bytes(&gAudio.i2c, &reg, 1, 2) != 0) return false;
    for (unsigned t = 0; t < 25; ++t) {
        int st = geni_i2c_poll(&gAudio.i2c);
        if (st == GeniDone) {
            out = (uint16_t)(((gAudio.i2c.rx & 0xffu) << 8) | ((gAudio.i2c.rx >> 8) & 0xffu));
            return true;
        }
        if (st == GeniFailed) return false;
        IOSleep(1);
    }
    geniDrain();
    return false;
}

bool fs19xxWrite16(uint8_t addr, uint8_t reg, uint16_t val) {
    gAudio.i2c.address = addr;
    const uint8_t pkt[3] = {reg, (uint8_t)(val >> 8), (uint8_t)(val & 0xffu)};
    if (geni_i2c_start_write_bytes(&gAudio.i2c, pkt, 3) != 0) return false;
    for (unsigned t = 0; t < 25; ++t) {
        int st = geni_i2c_poll(&gAudio.i2c);
        if (st == GeniDone) return true;
        if (st == GeniFailed) return false;
        IOSleep(1);
    }
    geniDrain();
    return false;
}

bool fs19xxReadStable(uint8_t addr, uint8_t reg, uint16_t &val) {
    uint16_t prev = 0, cur = 0;
    for (unsigned i = 0; i < 5; ++i) {
        if (!fs19xxRead16(addr, reg, cur)) return false;
        if (i && cur == prev) break;
        prev = cur;
    }
    val = cur;
    return true;
}

bool fs19xxApplyUnit(uint8_t addr, const UkeFs19xxUnit &u) {
    const uint8_t reg = (uint8_t)(u.ctrl & 0xffu);
    const unsigned pos = (u.ctrl >> 8) & 0xfu, len = (u.ctrl >> 12) & 0xfu;
    if (pos == 0xfu && len > 0) {
        if (len == 1u) { IOSleep(u.val <= 100u ? u.val : 100u); return true; }
        if (len == 2u) {
            const unsigned wlen = (u.val >> 12) & 0xfu, wpos = (u.val >> 8) & 0xfu, want = u.val & 0xffu;
            if (wlen >= 8u) return false;
            const unsigned mask = (1u << (wlen + 1u)) - 1u;
            for (unsigned tries = 0; tries < 35; ++tries) {
                IOSleep(1);
                uint16_t cur = 0;
                if (!fs19xxReadStable(addr, reg, cur)) return false;
                if (((cur >> wpos) & mask) == want) return true;
            }
        }
        return true;
    }
    if (pos == 0 && len == 15u) return fs19xxWrite16(addr, reg, u.val);
    const uint16_t mask = (uint16_t)((((1u << (len + 1u)) - 1u) << pos) & 0xffffu);
    uint16_t cur = 0;
    if (!fs19xxReadStable(addr, reg, cur)) return false;
    cur = (uint16_t)((cur & ~mask) | (((uint32_t)u.val << pos) & mask));
    return fs19xxWrite16(addr, reg, cur);
}

bool probeFs19xxAmps() {
    gAudio.gcc = mapWin(0x100000, 0x80000, gAudio.gccMap);
    gAudio.se = mapWin(0x88c000, 0x4000, gAudio.seMap);
    gAudio.tlmm = mapWin(0xf100000, 0x9d000, gAudio.tlmmMap);
    if (!gAudio.gcc || !gAudio.se || !gAudio.tlmm) return false;
    {
        AppsSmmuLock lock;
        gAudio.gcc[0x52010 / 4] |= (1u << 3) | (1u << 0) | (1u << 2) | (1u << 1) | (1u << 7);
        __asm__ volatile("dsb sy" ::: "memory");
    }
    for (unsigned i = 0; i < 1000 && (gAudio.gcc[0x1e3ac / 4] & (1u << 31)); ++i) IODelay(1);
    unsigned clockSelect = 0;
    const uint32_t dfsCmd = gAudio.gcc[(0x1e3b8 + 0x14) / 4];
    if (dfsCmd & 1u) {
        while (clockSelect < 8 && (gAudio.gcc[(0x1e3b8 + 0x1c + 4 * clockSelect) / 4] & 0x371fu) != 1u) ++clockSelect;
        if (clockSelect == 8) {
            clockSelect = 0;
            while (clockSelect < 8 && (gAudio.gcc[(0x1e3b8 + 0x1c + 4 * clockSelect) / 4] & 0x371fu) != 0u) ++clockSelect;
        }
        if (clockSelect == 8) clockSelect = gAudio.se[0x7c / 4] & 7u;
    } else if ((gAudio.gcc[0x1e3bc / 4] & 0x371fu) != 1u) {
        gAudio.gcc[0x1e3bc / 4] = (gAudio.gcc[0x1e3bc / 4] & ~0x371fu) | 1u;
        gAudio.gcc[0x1e3b8 / 4] |= 1u;
        __asm__ volatile("dsb sy" ::: "memory");
        for (unsigned i = 0; i < 2000 && (gAudio.gcc[0x1e3b8 / 4] & 1u); ++i) IODelay(1);
    }
    auto setI2cPin = [&](unsigned gpio) {
        volatile uint32_t *p = gAudio.tlmm + (gpio * 4096u) / 4u;
        uint32_t cfg = p[0];
        cfg &= ~((15u << 2) | (7u << 6) | (1u << 9) | 3u);
        cfg |= (1u << 2) | 3u;
        p[0] = cfg;
        __asm__ volatile("dsb sy" ::: "memory");
    };
    setI2cPin(44); setI2cPin(45);
    for (unsigned i = 0; i < 4; ++i) setResetPin(kResetGpio[i], 0);
    IOSleep(15);
    for (unsigned i = 0; i < 4; ++i) setResetPin(kResetGpio[i], 1);
    IOSleep(20);
    gAudio.se[0x28 / 4] |= 0x7fu; gAudio.se[0xe30 / 4] |= 0xfu; gAudio.se[0x24 / 4] = 0x7fu;
    gAudio.se[0x20 / 4] = 1u; gAudio.se[0xe18 / 4] = 0u; gAudio.se[0x7c / 4] = clockSelect;
    gAudio.se[GENI_CLK_CFG / 4] = (7u << 4) | 1u; gAudio.se[GENI_SCL_COUNTERS / 4] = (10u << 20) | (12u << 10) | 26u;
    __asm__ volatile("dsb sy" ::: "memory");
    const GeniIo io = {audioIoRead, audioIoWrite, const_cast<uint32_t *>(gAudio.se)};
    uint32_t geniCfg = 0;
    if (geni_i2c_prepare(&gAudio.i2c, &io, 0x34u, &geniCfg) != 0) { IOLog("UKE AUDIO: geni_prep fail cfg=%x st=%x\n", geniCfg, gAudio.se[0x40 / 4]); return false; }
    auto pinLevel = [&](unsigned gpio) -> uint32_t { return gAudio.tlmm[(gpio * 4096u + 4u) / 4u] & 1u; };
    const uint32_t pins = (pinLevel(44) << 0) | (pinLevel(45) << 1) | (pinLevel(30) << 2) |
                          (pinLevel(149) << 3) | (pinLevel(124) << 4) | (pinLevel(123) << 5);
    unsigned found = 0; uint16_t ids[4] = {}; uint32_t acked = 0;
    for (unsigned i = 0; i < 4; ++i) {
        uint16_t id = 0;
        if (fs19xxRead16(kAmpAddr[i], 0x03u, id) && (id >> 8) == 0x29u) {
            ids[found++] = id; gAudio.ampMask |= (uint8_t)(1u << i); acked |= (1u << (kAmpAddr[i] - 0x30u));
        }
    }
    native_audio_probe_stats[1] = (int32_t)found;
    native_audio_probe_stats[2] = (int32_t)(acked | (pins << 16) | ((clockSelect & 0xfu) << 24) | ((dfsCmd & 1u) << 28));
    native_audio_probe_stats[7] = found ? (int32_t)((uint32_t)ids[0] | ((uint32_t)ids[1] << 16))
                                         : (int32_t)(((uint32_t)gAudio.i2c.error << 24) | (gAudio.i2c.error_status & 0xffffffu));
    IOLog("UKE AUDIO: fs19xx found=%u mask=0x%x ids=%x/%x/%x/%x pins=0x%x\n",
           found, gAudio.ampMask, ids[0], ids[1], ids[2], ids[3], pins);
    for (unsigned i = 0; i < 4; ++i) setResetPin(kResetGpio[i], 0);
    return found > 0;
}

bool fs19xxPowerUpAll() {
    if (!gAudio.ampMask) return false;
    for (unsigned i = 0; i < 4; ++i) setResetPin(kResetGpio[i], 0);
    IOSleep(10);
    for (unsigned i = 0; i < 4; ++i) setResetPin(kResetGpio[i], 1);
    IOSleep(5);
    unsigned okCount = 0;
    for (unsigned i = 0; i < 4; ++i) {
        if (!(gAudio.ampMask & (1u << i))) continue;
        const UkeFs19xxDevOverride &p = kUkeFs19xxDevs[i];
        const uint8_t addr = p.addr;
        bool inited = false;
        for (unsigned tries = 0; tries < 5 && !inited; ++tries) {
            uint16_t v = 0;
            fs19xxWrite16(addr, 0x10u, 0x0002u);
            fs19xxRead16(addr, 0x10u, v);
            IOSleep(15);
            fs19xxWrite16(addr, 0x10u, 0x0001u);
            if (fs19xxRead16(addr, 0x0eu, v) && (v == 0x0003u || v == 0x0300u)) inited = true;
        }
        if (!inited) continue;
        bool ok = fs19xxWrite16(addr, 0x14u, (uint16_t)(p.tcoef << 1));
        for (unsigned j = 0; j < 51u && ok; ++j) {
            UkeFs19xxUnit u = kUkeFs19xxCommon[j];
            if (j == 24u) u.val = p.val24; else if (j == 25u) u.val = p.val25;
            ok = fs19xxApplyUnit(addr, u);
        }
        for (unsigned j = 0; j < 15u && ok; ++j) ok = fs19xxApplyUnit(addr, kUkeFs19xxMusic[j]);
        if (ok) ok = fs19xxWrite16(addr, 0x30u, 0x0310u);
        IOSleep(10);
        uint16_t i2s = 0;
        if (ok) ok = fs19xxReadStable(addr, 0x17u, i2s);
        if (ok) {
            i2s = (uint16_t)((i2s & 0x0fffu) | (0x9u << 12) | (1u << 11));
            ok = fs19xxWrite16(addr, 0x17u, i2s);
        }
        if (ok) ok = fs19xxWrite16(addr, 0x0bu, 0xca91u);
        if (ok) ok = fs19xxWrite16(addr, 0xa1u, 0x0260u);
        if (ok) ok = fs19xxWrite16(addr, 0xa2u, 0x0540u);
        if (ok) ok = fs19xxWrite16(addr, 0xa3u, 0x0018u);
        fs19xxWrite16(addr, 0x0bu, 0x0000u);
        if (ok) ok = fs19xxWrite16(addr, 0x11u, 0x00efu);
        if (ok) ok = fs19xxWrite16(addr, 0x10u, 0x0000u);
        if (ok) ok = fs19xxWrite16(addr, 0x16u, (0xdfu << 8) | 0x00c0u);
        if (ok) ok = fs19xxWrite16(addr, 0x30u, 0x0310u);
        if (ok) ++okCount;
    }
    IOLog("UKE AUDIO: fs19xx powerUp ok=%u\n", okCount);
    return okCount > 0;
}

void fs19xxUnmuteAll() {
    IOSleep(30);
    uint32_t lockedMask = 0; uint16_t st[4] = {};
    for (unsigned poll = 0; poll < 40 && lockedMask != gAudio.ampMask; ++poll) {
        for (unsigned i = 0; i < 4; ++i) {
            if (!(gAudio.ampMask & (1u << i)) || (lockedMask & (1u << i))) continue;
            if (fs19xxRead16(kAmpAddr[i], 0x00u, st[i]) && (st[i] & 0x0002u)) lockedMask |= (1u << i);
        }
        if (lockedMask != gAudio.ampMask) IOSleep(10);
    }
    for (unsigned i = 0; i < 4; ++i) {
        if (!(lockedMask & (1u << i))) continue;
        fs19xxWrite16(kAmpAddr[i], 0x30u, 0x0210u);
        IOSleep(10);
        uint16_t ts = 0;
        if (fs19xxReadStable(kAmpAddr[i], 0x4cu, ts) && !(ts & 0x0008u))
            fs19xxWrite16(kAmpAddr[i], 0x4cu, (uint16_t)(ts | 0x0008u));
    }
    gAudio.unmuted = (lockedMask != 0);
    native_audio_probe_stats[6] = (int32_t)lockedMask;
    IOLog("UKE AUDIO: fs19xx unmute locked=0x%x st=%x/%x/%x/%x\n", lockedMask, st[0], st[1], st[2], st[3]);
}

void fs19xxPowerDownAll() {
    for (unsigned i = 0; i < 4; ++i) if (gAudio.ampMask & (1u << i)) fs19xxWrite16(kAmpAddr[i], 0x30u, 0x0310u);
    IOSleep(10);
    for (unsigned i = 0; i < 4; ++i) {
        if (!(gAudio.ampMask & (1u << i))) continue;
        fs19xxWrite16(kAmpAddr[i], 0x10u, 0x0001u);
        fs19xxWrite16(kAmpAddr[i], 0x11u, 0x0000u);
    }
    for (unsigned i = 0; i < 4; ++i) setResetPin(kResetGpio[i], 0);
    gAudio.unmuted = false;
}

void dspState(void *, int up) { __atomic_store_n(&gAudio.up, up ? 1u : 0u, __ATOMIC_RELEASE); }

void dspReceive(void *, const uint8_t *data, uint32_t bytes) {
    if (!data || !bytes || bytes > GPR_MAX_PACKET || !gAudio.lock) return;
    const auto st = IOSimpleLockLockDisableInterrupt(gAudio.lock);
    if (gAudio.count < kReplySlots) {
        Reply &slot = gAudio.replies[(gAudio.head + gAudio.count) % kReplySlots];
        slot.bytes = bytes;
        memcpy(slot.data, data, bytes);
        ++gAudio.count;
    }
    IOSimpleLockUnlockEnableInterrupt(gAudio.lock, st);
}

bool nextAnswer(ArAnswer &a, uint32_t ms) {
    const uint64_t end = nowMs() + ms;
    while (true) {
        Reply r = {}; bool got = false;
        const auto st = IOSimpleLockLockDisableInterrupt(gAudio.lock);
        if (gAudio.count) {
            r = gAudio.replies[gAudio.head];
            gAudio.head = (gAudio.head + 1u) % kReplySlots;
            --gAudio.count;
            got = true;
        }
        IOSimpleLockUnlockEnableInterrupt(gAudio.lock, st);
        if (got) { if (ar_parse(r.data, r.bytes, &a) > 0) return true; continue; }
        if (nowMs() >= end) return false;
        IOSleep(1);
    }
}

bool sendPkt(const uint8_t *pkt, uint32_t len) {
    return len && gAudio.channel && sheng_adsp_send(gAudio.channel, pkt, len) == 0;
}

void handleAsync(const ArAnswer &a);

bool command(uint32_t len, const uint8_t *pkt, uint32_t opcode) {
    if (!sendPkt(pkt, len)) return false;
    const uint64_t end = nowMs() + 2000;
    ArAnswer a;
    while (nowMs() < end && nextAnswer(a, 2000)) {
        if (a.opcode == GPR_OP_BASIC_RESULT && a.result_opcode == opcode) {
            native_audio_probe_stats[4] = (int32_t)a.status;
            return a.status == 0;
        }
        if (opcode == AR_OP_MEM_MAP && a.opcode == AR_OP_MEM_MAP_DONE) {
            gAudio.handle = a.handle;
            return a.handle != 0;
        }
        if (opcode == AR_OP_PRM_REQUEST && a.opcode == AR_OP_PRM_REQUEST_DONE) {
            native_audio_probe_stats[4] = (int32_t)a.status;
            return a.status == 0;
        }
        handleAsync(a);
    }
    native_audio_probe_stats[5] = native_audio_probe_stats[5] + 1;
    return false;
}

bool dspReady() {
    uint8_t b[GPR_MAX_PACKET];
    for (unsigned q = 0; q < 100; ++q) {
        const GprPacket p = {.dst_domain = GPR_DOMAIN_ADSP, .src_domain = GPR_DOMAIN_APPS,
                             .src_port = kPort, .dst_port = GPR_PORT_APM,
                             .token = ++gAudio.token, .opcode = GPR_OP_APM_GET_SPF_STATE};
        if (sendPkt(b, gpr_encode(b, sizeof b, &p, nullptr, 0))) {
            const uint64_t end = nowMs() + 1000;
            ArAnswer a;
            while (nowMs() < end && nextAnswer(a, 1000)) {
                if (a.opcode == GPR_OP_APM_SPF_STATE) {
                    native_audio_probe_stats[3] = native_audio_probe_stats[3] + 1;
                    native_audio_probe_stats[4] = (int32_t)a.status;
                    if (a.status == 1) return true;
                    break;
                }
            }
        }
        IOSleep(100);
    }
    return false;
}

bool setupBufferAndSmmu() {
    uint64_t pa = kLowBuffer;
    PE_parse_boot_argn("audio-pa", &pa, sizeof pa);
    if ((pa & 0xfffu) || pa + kBufferBytes > 0x100000000ULL) return false;
    volatile uint32_t *buf = mapWin(pa, kBufferBytes, gAudio.lowMap, kIOMapCopybackCache);
    volatile uint32_t *smmu = mapWin(kSmmuBase, kSmmuSize, gAudio.smmuMap, kIOMapInhibitCache);
    if (!buf || !smmu) return false;
    gAudio.bufferPa = pa;
    gAudio.dspAddr = pa | (1ULL << 32);
    gAudio.bufferVa = reinterpret_cast<uint8_t *>(const_cast<uint32_t *>(buf));
    for (size_t i = 0; i < kBufferBytes / 4u; ++i) buf[i] = 0;
    cacheClean(gAudio.bufferVa, kBufferBytes);
    struct smmu_io io = {const_cast<uint32_t *>(smmu), smmuRd, smmuWr};
    AppsSmmuLock smmuGuard;
    if (!smmuGuard.ready()) return false;
    static const uint16_t kStreams[2] = {0x1001u, 0x1061u};
    unsigned okMask = 0;
    for (unsigned i = 0; i < 2; ++i) {
        struct smmu_plan plan = smmu_plan_bypass(&io, kStreams[i], gAudio.bufferPa, kBufferBytes);
        const char *e = plan.error ? plan.error : smmu_configure_bypass(&io, &plan, kStreams[i]);
        if (!e) okMask |= (1u << i);
        else IOLog("UKE AUDIO: smmu 0x%x err=%s\n", kStreams[i], e);
    }
    IOLog("UKE AUDIO: smmu bypass mask=0x%x pa=0x%llx\n", okMask, (unsigned long long)pa);
    return (okMask & 1u) != 0;
}

bool setupLpassPins() {
    uint8_t b[GPR_MAX_PACKET];
    const bool v1 = command(ar_prm_vote(b, sizeof b, AR_PRM_IID, ++gAudio.token, AR_HW_MACRO, 1), b, AR_OP_PRM_REQUEST);
    const bool v2 = command(ar_prm_vote(b, sizeof b, AR_PRM_IID, ++gAudio.token, AR_HW_DCODEC, 1), b, AR_OP_PRM_REQUEST);
    IOLog("UKE AUDIO: PRM votes macro=%u dcodec=%u\n", (unsigned)v1, (unsigned)v2);
    if (!v1 || !v2) return false;
    gAudio.lpi = mapWin(kLpassTlmm, 0x17000, gAudio.lpiMap);
    if (!gAudio.lpi) return false;
    static const struct { unsigned pin; uint32_t pull; } pins[4] = {{6u, 0u}, {7u, 0u}, {8u, 0u}, {9u, 1u}};
    for (const auto &p : pins) gAudio.lpi[(p.pin * 0x1000u) / 4u] = (2u << 2) | (3u << 6) | p.pull;
    __asm__ volatile("dsb sy" ::: "memory");
    return true;
}

bool openTdmGraphs() {
    uint8_t b[GPR_MAX_PACKET];
    const ArFormat f = {kRate, 16u, (uint16_t)kDspChannels};
    if (!command(ar_open_uke_speaker_device(b, sizeof b, kPort, ++gAudio.token), b, AR_OP_GRAPH_OPEN)) { IOLog("UKE AUDIO: open dev fail\n"); return false; }
    if (!command(ar_config_uke_speaker_device(b, sizeof b, kPort, ++gAudio.token, &f), b, AR_OP_SET_CFG)) { IOLog("UKE AUDIO: cfg dev fail\n"); return false; }
    if (!command(ar_open_uke_playback_stream(b, sizeof b, kPort, ++gAudio.token), b, AR_OP_GRAPH_OPEN)) { IOLog("UKE AUDIO: open stream fail\n"); return false; }
    if (!command(ar_config_uke_playback_stream(b, sizeof b, kPort, ++gAudio.token, &f), b, AR_OP_SET_CFG)) { IOLog("UKE AUDIO: cfg stream fail\n"); return false; }
    if (!command(ar_config_uke_playback_shmem(b, sizeof b, kPort, ++gAudio.token, &f), b, AR_OP_SET_CFG)) { IOLog("UKE AUDIO: cfg shmem fail\n"); return false; }
    if (!command(ar_map(b, sizeof b, kPort, ++gAudio.token, gAudio.dspAddr, kBufferBytes), b, AR_OP_MEM_MAP)) { IOLog("UKE AUDIO: mem map fail\n"); return false; }
    IOLog("UKE AUDIO: TDM graphs opened & mapped handle=0x%x\n", gAudio.handle);
    return true;
}

bool setupSharedRings() {
    const IOOptionBits shared = static_cast<IOOptionBits>(kIODirectionInOut) | static_cast<IOOptionBits>(kIOMemoryKernelUserShared);
    gAudio.control = OSSharedPtr<IOBufferMemoryDescriptor>(IOBufferMemoryDescriptor::inTaskWithOptions(kernel_task, shared, 4096, 4096), OSNoRetain);
    gAudio.outRing = OSSharedPtr<IOBufferMemoryDescriptor>(IOBufferMemoryDescriptor::inTaskWithOptions(kernel_task, shared, kRingFrames * SHENG_AUDIO_OUT_CHANNELS * 2u, 4096), OSNoRetain);
    gAudio.inRing = OSSharedPtr<IOBufferMemoryDescriptor>(IOBufferMemoryDescriptor::inTaskWithOptions(kernel_task, shared, kRingFrames * SHENG_AUDIO_IN_CHANNELS * 2u, 4096), OSNoRetain);
    if (!gAudio.control || !gAudio.outRing || !gAudio.inRing) return false;
    gAudio.ctl = static_cast<ShengAudioControl *>(gAudio.control->getBytesNoCopy());
    gAudio.out = static_cast<int16_t *>(gAudio.outRing->getBytesNoCopy());
    gAudio.in = static_cast<int16_t *>(gAudio.inRing->getBytesNoCopy());
    memset(gAudio.ctl, 0, 4096);
    memset(gAudio.out, 0, kRingFrames * SHENG_AUDIO_OUT_CHANNELS * 2u);
    memset(gAudio.in, 0, kRingFrames * SHENG_AUDIO_IN_CHANNELS * 2u);
    mach_timebase_info_data_t tb;
    clock_timebase_info(&tb);
    ShengAudioControl *c = gAudio.ctl;
    c->rate = kRate; c->out_channels = SHENG_AUDIO_OUT_CHANNELS; c->in_channels = SHENG_AUDIO_IN_CHANNELS;
    c->period_frames = kPeriodFrames; c->ring_frames = kRingFrames; c->lead_frames = kLeadFrames;
    const uint64_t num = 1000000000ULL * tb.denom;
    c->ticks_per_frame_q32 = div128_64(num >> 32, num << 32, (uint64_t)kRate * tb.numer);
    c->out_anchor_host = mach_absolute_time(); c->in_anchor_host = c->out_anchor_host;
    c->version = SHENG_AUDIO_VERSION; c->state = ShengAudioOutputReady;
    __atomic_store_n(&c->magic, SHENG_AUDIO_MAGIC, __ATOMIC_RELEASE);
    return true;
}

bool submit(uint64_t n) {
    uint8_t b[GPR_MAX_PACKET];
    const uint32_t slot = (uint32_t)(n % kDmaSlots);
    int16_t *dst = reinterpret_cast<int16_t *>(gAudio.bufferVa + slot * kPeriodBytes);
    const uint32_t at = (uint32_t)((n * kPeriodFrames) % kRingFrames);
    for (uint32_t i = 0; i < kPeriodFrames; ++i) {
        const uint32_t idx = (at + i) % kRingFrames;
        const int16_t l = gAudio.out[idx * 2u], r = gAudio.out[idx * 2u + 1u];
        dst[i * 4u + 0u] = l; dst[i * 4u + 1u] = r; dst[i * 4u + 2u] = l; dst[i * 4u + 3u] = r;
        if (!gAudio.tone) { gAudio.out[idx * 2u] = 0; gAudio.out[idx * 2u + 1u] = 0; }
    }
    cacheClean(dst, kPeriodBytes);
    if (!sendPkt(b, ar_write_uke(b, sizeof b, kPort, (uint32_t)n, gAudio.dspAddr + slot * kPeriodBytes, gAudio.handle, kPeriodBytes))) return false;
    ++gAudio.inFlight;
    return true;
}

/* ---- SM7675 WCD939x Microphone Capture (AMIC1 -> ADC1 -> TX SWR -> TX DEC0 -> TX_CODEC_DMA_TX_3) ---- */
uint32_t mmioRd(volatile uint32_t *base, uint32_t off) { return base[off / 4u]; }
void mmioWr(volatile uint32_t *base, uint32_t off, uint32_t val) {
    base[off / 4u] = val;
    __asm__ volatile("dsb sy" ::: "memory");
}

bool micVoteRail(const uint8_t *db, size_t dbSize, volatile uint32_t *rsc,
                 const QcomRscLayout &layout, const char *name, uint32_t mv, uint32_t mode) {
    QcomRpmhResource res = {};
    if (qcom_cmd_db_find(db, dbSize, name, &res) != QcomRpmhOk) return false;
    auto sendOne = [&](uint32_t addr, uint32_t val) {
        QcomRpmhWrite writes[16];
        const unsigned n = qcom_rpmh_active_request(&layout, 2u, &addr, &val, 1u, 1, writes, 16u);
        for (unsigned i = 0; i < n; ++i) {
            const uint32_t off = 0xd00u + writes[i].offset;
            const uint32_t v = writes[i].mask == QCOM_RPMH_WHOLE_WORD
                ? writes[i].value
                : ((mmioRd(rsc, off) & ~writes[i].mask) | (writes[i].value & writes[i].mask));
            mmioWr(rsc, off, v);
        }
        IOSleep(2);
        const unsigned m = qcom_rpmh_finish(&layout, 2u, writes, 16u);
        for (unsigned i = 0; i < m; ++i) {
            const uint32_t off = 0xd00u + writes[i].offset;
            const uint32_t v = writes[i].mask == QCOM_RPMH_WHOLE_WORD
                ? writes[i].value
                : ((mmioRd(rsc, off) & ~writes[i].mask) | (writes[i].value & writes[i].mask));
            mmioWr(rsc, off, v);
        }
    };
    sendOne(res.address + 8u, mode);
    sendOne(res.address, mv);
    sendOne(res.address + 4u, 1u);
    return true;
}

bool micRails() {
    constexpr size_t kDbSize = 0x20000u;
    uint8_t *db = static_cast<uint8_t *>(IOMallocData(kDbSize));
    if (!db) return false;
    IOMemoryMap *dbMap = nullptr, *rscMap = nullptr;
    volatile uint32_t *dbw = mapWin(0x81c60000ULL, kDbSize, dbMap);
    volatile uint32_t *rsc = mapWin(0x17a20000ULL, 0x10000u, rscMap);
    bool ok = false;
    if (dbw && rsc) {
        for (size_t i = 0; i < kDbSize; i += 4u) {
            const uint32_t w = dbw[i / 4u];
            memcpy(db + i, &w, 4u);
        }
        const QcomRscLayout layout = qcom_rsc_layout(mmioRd(rsc, 0u));
        const bool l7 = micVoteRail(db, kDbSize, rsc, layout, "ldob7", 1800u, 7u);
        const bool bob = micVoteRail(db, kDbSize, rsc, layout, "bobb1", 3296u, 3u) ||
                         micVoteRail(db, kDbSize, rsc, layout, "bobb", 3296u, 3u);
        native_mic_stats[2] = (l7 ? 1 : 0) | (bob ? 2 : 0);
        ok = l7;
    }
    if (rscMap) rscMap->release();
    if (dbMap) dbMap->release();
    IOFreeData(db, kDbSize);
    return ok;
}

uint32_t swrPack(uint8_t data, uint8_t dev, uint8_t id, uint16_t reg) {
    return reg | ((uint32_t)id << 16) | ((uint32_t)dev << 20) | ((uint32_t)data << 24);
}
uint8_t swrNextId() { gAudio.swrId = gAudio.swrId < 14u ? gAudio.swrId + 1u : 0u; return gAudio.swrId; }

bool swrWrite(uint8_t dev, uint16_t reg, uint8_t value) {
    for (unsigned i = 0; i < 100u && ((mmioRd(gAudio.swr, 0x5050u) >> 8) & 0x1fu) >= 8u; ++i) IODelay(50);
    mmioWr(gAudio.swr, 0x5020u, swrPack(value, dev, swrNextId(), reg));
    return true;
}

bool swrRead(uint8_t dev, uint16_t reg, uint8_t *value) {
    const uint8_t id = swrNextId();
    mmioWr(gAudio.swr, 0x5024u, swrPack(1u, dev, id, reg));
    for (unsigned i = 0; i < 200u; ++i) {
        if ((mmioRd(gAudio.swr, 0x5050u) >> 16) & 0x1fu) {
            const uint32_t v = mmioRd(gAudio.swr, 0x5040u);
            if (((v >> 8) & 0xfu) == id) { *value = (uint8_t)v; return true; }
            mmioWr(gAudio.swr, 0x308u, 1u);
            break;
        }
        IODelay(50);
    }
    native_mic_stats[14] = native_mic_stats[14] + 1;
    return false;
}

bool swrUpdate(uint8_t dev, uint16_t reg, uint8_t mask, uint8_t value) {
    uint8_t v = 0;
    if (!swrRead(dev, reg, &v)) return false;
    return swrWrite(dev, reg, (uint8_t)((v & ~mask) | (value & mask)));
}

bool askCapture(uint64_t n) {
    uint8_t b[GPR_MAX_PACKET];
    const uint32_t slot = (uint32_t)(n % kCapSlots);
    if (!sendPkt(b, ar_read(b, sizeof b, kPort, (uint32_t)n, gAudio.dspAddr + kCapOffset + slot * kCapBytes, gAudio.handle, kCapBytes)))
        return false;
    ++gAudio.capInFlight;
    native_mic_capture[2] = native_mic_capture[2] + 1;
    return true;
}

void startInput() {
    if (gAudio.capturing || !gAudio.micReady) return;
    uint8_t b[GPR_MAX_PACKET];
    for (uint32_t sg : kMicUp)
        command(ar_graph_command(b, sizeof b, kPort, ++gAudio.token, AR_OP_GRAPH_PREPARE, sg), b, AR_OP_GRAPH_PREPARE);
    for (uint32_t sg : kMicUp)
        if (!command(ar_graph_command(b, sizeof b, kPort, ++gAudio.token, AR_OP_GRAPH_START, sg), b, AR_OP_GRAPH_START)) return;
    ShengAudioControl *c = gAudio.ctl;
    gAudio.capPos = framesNow();
    if (c) { c->in_written = gAudio.capPos; c->in_frames = 0; }
    if (gAudio.in) memset(gAudio.in, 0, kRingFrames * SHENG_AUDIO_IN_CHANNELS * 2u);
    gAudio.capNext = gAudio.capDone = 0;
    gAudio.capInFlight = 0;
    gAudio.capturing = true;
    while (gAudio.capInFlight < kInFlight && askCapture(gAudio.capNext)) ++gAudio.capNext;
    if (c) __atomic_or_fetch(&c->state, ShengAudioInputRunning, __ATOMIC_ACQ_REL);
    IOLog("UKE MIC: capture started\n");
}

void stopInput() {
    if (!gAudio.capturing) return;
    gAudio.capturing = false;
    uint8_t b[GPR_MAX_PACKET];
    for (uint32_t sg : kMicDown)
        command(ar_graph_command(b, sizeof b, kPort, ++gAudio.token, AR_OP_GRAPH_STOP, sg), b, AR_OP_GRAPH_STOP);
    if (gAudio.ctl) __atomic_and_fetch(&gAudio.ctl->state, ~ShengAudioInputRunning, __ATOMIC_ACQ_REL);
    IOLog("UKE MIC: capture stopped frames=%llu peak=%d\n",
          (unsigned long long)(gAudio.capDone * kPeriodFrames), native_mic_capture[5]);
}

void captured(const ArAnswer &a) {
    if (gAudio.capInFlight) --gAudio.capInFlight;
    if (a.address < gAudio.dspAddr + kCapOffset) return;
    const uint32_t slot = (uint32_t)((a.address - (gAudio.dspAddr + kCapOffset)) / kCapBytes) % kCapSlots;
    const uint32_t bytes = (a.data_bytes && a.data_bytes <= kCapBytes) ? (a.data_bytes & ~1u) : kCapBytes;
    const int16_t *src = reinterpret_cast<const int16_t *>(gAudio.bufferVa + kCapOffset + slot * kCapBytes);
    cacheInvalidate(src, bytes);
    const uint32_t count = bytes / 2u;
    const uint64_t now = framesNow();
    if (gAudio.capPos + kRingFrames / 2u < now || gAudio.capPos > now + kRingFrames / 2u) gAudio.capPos = now;
    const uint64_t t = gAudio.capPos;
    int32_t peak = 0;
    for (uint32_t i = 0; i < count; ++i) {
        const int16_t s = src[i];
        if (gAudio.in) gAudio.in[(t + i) % kRingFrames] = s;
        const int32_t v = s < 0 ? -s : s;
        if (v > peak) peak = v;
    }
    gAudio.capPos = t + count;
    ++gAudio.capDone;
    if (gAudio.ctl) {
        gAudio.ctl->in_written = gAudio.capPos;
        gAudio.ctl->in_frames = gAudio.ctl->in_frames + count;
    }
    native_mic_capture[1] = (int32_t)a.status;
    native_mic_capture[3] = native_mic_capture[3] + 1;
    native_mic_capture[4] = native_mic_capture[4] + (int32_t)bytes;
    if (peak > native_mic_capture[5]) native_mic_capture[5] = peak;
    if (gAudio.capturing)
        while (gAudio.capInFlight < kInFlight && askCapture(gAudio.capNext)) ++gAudio.capNext;
}

bool micBringUp() {
    uint32_t micEn = 1u;
    if (PE_parse_boot_argn("uke-mic", &micEn, sizeof micEn) && micEn == 0u) return false;
    const uint64_t t0 = nowMs();
    native_mic_stats[0] = 1;
    if (!micRails()) { native_mic_stats[0] = -1; IOLog("UKE MIC: rails failed\n"); return false; }

    /* Request TX core clock via PRM (MACRO and DCODEC are already voted by setupLpassPins) */
    uint8_t b[GPR_MAX_PACKET];
    static const struct { uint32_t hz, attr; } kClocks[3] = {{19200000u, 1u}, {9600000u, 1u}, {19200000u, 0u}};
    bool clkOk = false;
    for (unsigned i = 0; i < 3u && !clkOk; ++i) {
        if (command(ar_prm_clock_attr(b, sizeof b, AR_PRM_IID, ++gAudio.token, AR_CLK_TX_CORE_MCLK, kClocks[i].hz, kClocks[i].attr),
                    b, AR_OP_PRM_REQUEST)) {
            clkOk = true;
            native_mic_stats[1] = (int32_t)(i + 1u);
        }
    }
    if (!clkOk) { native_mic_stats[0] = -2; IOLog("UKE MIC: TX_CORE_MCLK failed\n"); return false; }

    /* SM7675 WCD939x codec reset is LPI GPIO12 (0x06e80000 + 12*0x1000), active-low pulse -> output-high 16mA.
     * TX SoundWire pins: LPI GPIO 0 (clk), 1/2/14 (data), func=1, 4mA (1<<6), slew=1 (bits 11:12 on SM7675). */
    native_mic_stats[0] = 3;
    if (!gAudio.lpi) { native_mic_stats[0] = -3; return false; }
    mmioWr(gAudio.lpi, 12u * 0x1000u + 4u, 0u);
    mmioWr(gAudio.lpi, 12u * 0x1000u, (1u << 9) | (7u << 6));
    IOSleep(20);
    mmioWr(gAudio.lpi, 12u * 0x1000u + 4u, 1u << 1);
    IOSleep(20);
    static const struct { unsigned pin; uint32_t pull; } kSwrPins[4] = {{0u, 0u}, {1u, 2u}, {2u, 2u}, {14u, 2u}};
    for (const auto &p : kSwrPins)
        mmioWr(gAudio.lpi, p.pin * 0x1000u, (1u << 2) | (1u << 6) | (1u << 11) | p.pull);

    /* VA macro fsgen + SWR gate, then TX macro MCLK + SWR clock with reset pulse */
    native_mic_stats[0] = 4;
    gAudio.va = mapWin(kVaMacro, 0x1000u, gAudio.vaMap);
    gAudio.tx = mapWin(kTxMacro, 0x1000u, gAudio.txMap);
    gAudio.swr = mapWin(kSwrTx, 0x10000u, gAudio.swrMap);
    if (!gAudio.va || !gAudio.tx || !gAudio.swr) { native_mic_stats[0] = -4; return false; }
    mmioWr(gAudio.va, 0x0u, mmioRd(gAudio.va, 0x0u) | 1u);
    mmioWr(gAudio.va, 0x4u, mmioRd(gAudio.va, 0x4u) | 3u);
    mmioWr(gAudio.va, 0x4u, (mmioRd(gAudio.va, 0x4u) & ~2u) | 1u);
    mmioWr(gAudio.va, 0x80u, mmioRd(gAudio.va, 0x80u) | 2u);
    for (uint32_t r = 0xd0u; r <= 0xd8u; r += 4u)
        mmioWr(gAudio.va, r, (mmioRd(gAudio.va, r) & ~0xeeu) | 0xccu);
    mmioWr(gAudio.va, 0x8u, mmioRd(gAudio.va, 0x8u) | 2u);
    mmioWr(gAudio.va, 0x8u, mmioRd(gAudio.va, 0x8u) | 1u);
    mmioWr(gAudio.va, 0x8u, mmioRd(gAudio.va, 0x8u) & ~2u);

    mmioWr(gAudio.tx, 0x90u, mmioRd(gAudio.tx, 0x90u) | 1u);
    mmioWr(gAudio.tx, 0x0u, mmioRd(gAudio.tx, 0x0u) | 1u);
    mmioWr(gAudio.tx, 0x4u, mmioRd(gAudio.tx, 0x4u) | 1u);
    mmioWr(gAudio.tx, 0x8u, mmioRd(gAudio.tx, 0x8u) | 2u);
    mmioWr(gAudio.tx, 0x8u, mmioRd(gAudio.tx, 0x8u) | 1u);
    mmioWr(gAudio.tx, 0x8u, mmioRd(gAudio.tx, 0x8u) & ~2u);

    /* TX SoundWire master v2.0 bring-up */
    native_mic_stats[0] = 5;
    const uint32_t hwVer = mmioRd(gAudio.swr, 0x00u);
    native_mic_stats[3] = (int32_t)hwVer;
    if ((hwVer >> 24) != 2u) { native_mic_stats[0] = -5; IOLog("UKE MIC: bad swr ver=%x\n", hwVer); return false; }
    mmioWr(gAudio.swr, 0x008u, 1u);
    IOSleep(1);
    mmioWr(gAudio.swr, 0x101cu, (1u << 3) | 7u);
    mmioWr(gAudio.swr, 0x500u, 1u);
    mmioWr(gAudio.swr, 0x1048u, (mmioRd(gAudio.swr, 0x1048u) & ~(0x1fu << 17)) | (0x1fu << 17));
    mmioWr(gAudio.swr, 0x018u, 1u);
    mmioWr(gAudio.swr, 0x5060u, 1u);
    mmioWr(gAudio.swr, 0x314u, 7u | (1u << 31));
    mmioWr(gAudio.swr, 0x004u, 1u);
    mmioWr(gAudio.swr, 0x004u, 2u);
    mmioWr(gAudio.swr, 0x5008u, 0xffffffffu);
    mmioWr(gAudio.swr, 0x5004u, 0x1ffffu);
    mmioWr(gAudio.swr, 0x004u, 3u);
    for (unsigned i = 0; i < 500u && !(mmioRd(gAudio.swr, 0x5064u) & 1u); ++i) IOSleep(1);
    native_mic_stats[4] = (int32_t)mmioRd(gAudio.swr, 0x5064u);

    /* Wait for WCD939x TX slave enumeration */
    native_mic_stats[0] = 6;
    uint32_t slaves = 0;
    for (unsigned i = 0; i < 200u && !((slaves = mmioRd(gAudio.swr, 0x1090u)) & 0x3fffcu); ++i) IOSleep(5);
    native_mic_stats[5] = (int32_t)slaves;
    if (!(slaves & 0x3fffcu)) { native_mic_stats[0] = -6; IOLog("UKE MIC: no SWR slave (st=%x)\n", native_mic_stats[4]); return false; }
    unsigned dev = 1u;
    while (dev < 11u && ((slaves >> (2u * dev)) & 3u) == 0u) ++dev;
    gAudio.wcdDev = (uint8_t)dev;
    uint8_t id0 = 0, id1 = 0, efuse = 0;
    if (swrRead(gAudio.wcdDev, 0x50u, &id0) && swrRead(gAudio.wcdDev, 0x51u, &id1))
        native_mic_stats[9] = (int32_t)(id0 | ((uint32_t)id1 << 8));
    if (swrRead(gAudio.wcdDev, 0x34b0u, &efuse)) native_mic_stats[8] = efuse;

    /* WCD939x analog bias + MICBIAS1 (2.75V) + AMIC1 -> ADC1 (0x300e, BIT7 enable) -> Slave Port 1 Ch 1 -> Master Port 2 -> TX DEC0 */
    native_mic_stats[0] = 7;
    const uint8_t d = gAudio.wcdDev;
    bool ok = swrUpdate(d, 0x3001u, 0x80u, 0x80u) && swrUpdate(d, 0x3001u, 0x40u, 0x40u);
    IOSleep(10);
    ok = ok && swrUpdate(d, 0x3001u, 0x40u, 0u) &&
         swrUpdate(d, 0x345bu, 0x02u, 0x02u) && /* DIGITAL_CDC_DMIC_CTL clk scale */
         swrUpdate(d, 0x306bu, 0xe0u, 0xe0u) && /* MICB1_TEST_CTL_1 noise filt */
         swrUpdate(d, 0x3022u, 0x3fu, 0x23u) && /* ANA_MICB1 = 2.75 V */
         swrUpdate(d, 0x3022u, 0xc0u, 0x40u) && /* ANA_MICB1 enable */
         swrUpdate(d, 0x3408u, 0x18u, 0x18u) && /* DIGITAL_CDC_ANA_CLK_CTL: TX_DIV2 | TX_CLK */
         swrUpdate(d, 0x3457u, 0x03u, 0x02u) && /* DIGITAL_CDC_REQ_CTL: FS_RATE_4P8=1, NO_NOTCH=0 */
         swrUpdate(d, 0x300fu, 0x40u, 0x40u) && /* ANA_TX_CH2: HPF1_INIT=1 */
         swrUpdate(d, 0x3410u, 0x0fu, 0x03u) && /* DIGITAL_CDC_TX_ANA_MODE_0_1: TXD0 normal */
         swrUpdate(d, 0x3409u, 0x10u, 0x10u) && /* DIGITAL_CDC_DIG_CLK_CTL: TXD0_CLK_EN */
         swrUpdate(d, 0x300eu, 0x9fu, 0x88u) && /* ANA_TX_CH1 (0x300e): ADC1_EN (BIT7) + gain 8 (+12 dB) */
         swrUpdate(d, 0x300fu, 0x40u, 0x00u);   /* ANA_TX_CH2: HPF1_INIT=0 */
    if (!ok) { native_mic_stats[0] = -7; IOLog("UKE MIC: codec cfg failed dev=%u\n", dev); return false; }

    /* SoundWire Slave Data Port 1 (ADC1 = ch 1) & Master Data Port 2 (lane 1, sinterval 1) */
    for (uint16_t bank = 0; bank <= 0x10u && ok; bank += 0x10u)
        ok = swrWrite(d, (uint16_t)(0x122u + bank), 1u) &&
             swrWrite(d, (uint16_t)(0x123u + bank), 0u) &&
             swrWrite(d, (uint16_t)(0x124u + bank), 0u) &&
             swrWrite(d, (uint16_t)(0x125u + bank), 0u) &&
             swrWrite(d, (uint16_t)(0x126u + bank), 0xffu) &&
             swrWrite(d, (uint16_t)(0x128u + bank), 1u);
    ok = ok && swrWrite(d, 0x102u, 0u) && swrWrite(d, 0x103u, 0u) && swrWrite(d, 0x105u, 0x01u);
    for (uint16_t bank = 0; bank <= 0x10u && ok; bank += 0x10u) ok = swrWrite(d, (uint16_t)(0x120u + bank), 0x01u);
    if (!ok) { native_mic_stats[0] = -8; return false; }

    for (uint32_t bank = 0; bank < 2u; ++bank) {
        mmioWr(gAudio.swr, 0x1224u + 0x40u * bank, 0x01u | (0x01u << 24));
        mmioWr(gAudio.swr, 0x1228u + 0x40u * bank, 0x01u);
        mmioWr(gAudio.swr, 0x1234u + 0x40u * bank, 0xf0u);
    }
    mmioWr(gAudio.swr, 0x122cu, 0u);

    /* TX Macro Decimator 0: SWR_INPUT0 (mux=1), 48 kHz, HPF 150 Hz, digital gain +24 dB, clock on, unmuted */
    mmioWr(gAudio.tx, 0x100u, (mmioRd(gAudio.tx, 0x100u) & ~0xfu) | 1u);
    mmioWr(gAudio.tx, 0x104u, (mmioRd(gAudio.tx, 0x104u) & ~3u) | 1u);
    mmioWr(gAudio.tx, 0x404u, (mmioRd(gAudio.tx, 0x404u) & ~((3u << 5) | (3u << 1))) | (2u << 5));
    mmioWr(gAudio.tx, 0x40cu, 18u); /* CDC_TX0_TX_VOL_CTL = +18 dB */
    mmioWr(gAudio.tx, 0x400u, (mmioRd(gAudio.tx, 0x400u) & ~0x3fu) | 4u);
    mmioWr(gAudio.tx, 0x400u, mmioRd(gAudio.tx, 0x400u) | 0x20u);

    /* Open & configure AudioReach capture graphs (TX_CODEC_DMA_TX_3, 48 kHz mono S16_LE) */
    native_mic_stats[0] = 8;
    const ArFormat f = {kRate, 16u, 1u};
    if (!command(ar_open_mic_device(b, sizeof b, kPort, ++gAudio.token), b, AR_OP_GRAPH_OPEN) ||
        !command(ar_config_mic_device(b, sizeof b, kPort, ++gAudio.token, &f, 1u), b, AR_OP_SET_CFG) ||
        !command(ar_open_capture_stream(b, sizeof b, kPort, ++gAudio.token), b, AR_OP_GRAPH_OPEN) ||
        !command(ar_config_capture_stream(b, sizeof b, kPort, ++gAudio.token, &f), b, AR_OP_SET_CFG)) {
        native_mic_stats[0] = -9;
        IOLog("UKE MIC: AudioReach capture graph open/cfg failed\n");
        return false;
    }

    native_mic_stats[0] = 9;
    native_mic_stats[15] = (int32_t)(nowMs() - t0);
    gAudio.micReady = true;
    if (gAudio.ctl) __atomic_or_fetch(&gAudio.ctl->state, ShengAudioInputReady, __ATOMIC_ACQ_REL);
    IOLog("UKE MIC: WCD939x ready dev=%u id=%04x efuse=%02x rails=%d ms=%d\n",
          dev, native_mic_stats[9], efuse, native_mic_stats[2], native_mic_stats[15]);
    return true;
}

void handleAsync(const ArAnswer &a) {
    if (a.opcode == AR_OP_WRITE_DONE) {
        if (gAudio.inFlight) --gAudio.inFlight;
        ++gAudio.done;
        if (gAudio.ctl) gAudio.ctl->out_frames = gAudio.done * kPeriodFrames;
        native_audio_probe_stats[3] = native_audio_probe_stats[3] + 1;
        while (gAudio.running && gAudio.inFlight < kInFlight) { if (!submit(gAudio.next)) break; ++gAudio.next; }
    } else if (a.opcode == AR_OP_READ_DONE) {
        captured(a);
    }
}

bool graphCmd(uint32_t opcode) {
    uint8_t b[GPR_MAX_PACKET];
    const uint32_t first = opcode == AR_OP_GRAPH_STOP ? AR_SG_UKE_PLAY : AR_SG_UKE_SPEAKER;
    const uint32_t second = first == AR_SG_UKE_PLAY ? AR_SG_UKE_SPEAKER : AR_SG_UKE_PLAY;
    return command(ar_graph_command(b, sizeof b, kPort, ++gAudio.token, opcode, first), b, opcode) &&
           command(ar_graph_command(b, sizeof b, kPort, ++gAudio.token, opcode, second), b, opcode);
}

void startOutput() {
    if (gAudio.running) return;
    if (!fs19xxPowerUpAll()) return;
    if (!graphCmd(AR_OP_GRAPH_PREPARE) || !graphCmd(AR_OP_GRAPH_START)) { fs19xxPowerDownAll(); return; }
    if (!gAudio.tone) memset(gAudio.out, 0, kRingFrames * SHENG_AUDIO_OUT_CHANNELS * 2u);
    gAudio.next = gAudio.done = (framesNow() + kPeriodFrames - 1u) / kPeriodFrames;
    if (gAudio.ctl) gAudio.ctl->out_frames = 0;
    gAudio.inFlight = 0;
    gAudio.running = true;
    while (gAudio.inFlight < kInFlight && submit(gAudio.next)) ++gAudio.next;
    fs19xxUnmuteAll();
    if (gAudio.ctl) __atomic_or_fetch(&gAudio.ctl->state, ShengAudioOutputRunning, __ATOMIC_ACQ_REL);
}

void stopOutput() {
    if (!gAudio.running) return;
    gAudio.running = false;
    graphCmd(AR_OP_GRAPH_STOP);
    fs19xxPowerDownAll();
    if (gAudio.ctl) __atomic_and_fetch(&gAudio.ctl->state, ~ShengAudioOutputRunning, __ATOMIC_ACQ_REL);
}

void serve(uint32_t ms) {
    const uint64_t end = ms ? nowMs() + ms : 0;
    while (true) {
        if (!gAudio.tone) {
            const uint32_t want = __atomic_load_n(&gAudio.want, __ATOMIC_ACQUIRE);
            if ((want & ShengAudioOutputRunning) && !gAudio.running) startOutput();
            if (!(want & ShengAudioOutputRunning) && gAudio.running) stopOutput();
            if ((want & ShengAudioInputRunning) && !gAudio.capturing) startInput();
            if (!(want & ShengAudioInputRunning) && gAudio.capturing) stopInput();
        }
        ArAnswer a;
        if (nextAnswer(a, (gAudio.running || gAudio.capturing) ? 20u : 200u)) handleAsync(a);
        if (end && nowMs() >= end) return;
    }
}

void playBootTone() {
    for (uint32_t i = 0; i < kRingFrames; ++i)
        gAudio.out[i * 2u] = gAudio.out[i * 2u + 1u] = kSine[i % 64u];
    gAudio.tone = true;
    startOutput();
    serve(350);
    memset(gAudio.out, 0, kRingFrames * SHENG_AUDIO_OUT_CHANNELS * 2u);
    serve(60);
    stopOutput();
    gAudio.tone = false;
}

void worker(void *, wait_result_t) {
    gAudio.lock = IOSimpleLockAlloc();
    if (!gAudio.lock) { native_audio_probe_stats[0] = -1; return; }
    probeFs19xxAmps();
    static const ShengAdspClient client = {dspState, dspReceive};
    gAudio.channel = sheng_adsp_channel("adsp_apps", 512u, 20u, 0, &client, nullptr);
    if (!gAudio.channel) { native_audio_probe_stats[0] = -2; return; }
    native_audio_probe_stats[0] = 1;
    for (unsigned i = 0; i < 1500 && !__atomic_load_n(&gAudio.up, __ATOMIC_ACQUIRE); ++i) IOSleep(10);
    if (!__atomic_load_n(&gAudio.up, __ATOMIC_ACQUIRE)) { native_audio_probe_stats[0] = -3; return; }
    native_audio_probe_stats[0] = 2;
    if (!dspReady()) { native_audio_probe_stats[0] = -4; return; }
    native_audio_probe_stats[0] = 3;
    if (!gAudio.ampMask) return;
    if (!setupBufferAndSmmu()) { native_audio_probe_stats[0] = -5; return; }
    if (!setupLpassPins()) { native_audio_probe_stats[0] = -6; return; }
    if (!openTdmGraphs()) { native_audio_probe_stats[0] = -7; return; }
    native_audio_probe_stats[0] = 4;
    if (!setupSharedRings()) { native_audio_probe_stats[0] = -8; return; }

    uint32_t bootTone = 0;
    if (PE_parse_boot_argn("audio-tone", &bootTone, sizeof bootTone) && bootTone) playBootTone();

    /* Bring up WCD939x internal microphone capture (non-fatal if hardware/route unavailable) */
    micBringUp();

    void *modHandle = OSMetaClass::preModLoad(g_kernel_kmod_info.name);
    if (!modHandle) { native_audio_probe_stats[0] = -9; return; }
    native_audio_service_static_init();
    if (OSMetaClass::postModLoad(modHandle)) { native_audio_probe_stats[0] = -10; return; }
    sheng_audio_service_start();
    gAudio.ready = true;
    native_audio_probe_stats[0] = 5;
    IOLog("UKE AUDIO: ShengAudio service published, entering serve loop\n");
    serve(0);
}
}  // namespace

extern "C" IOBufferMemoryDescriptor *sheng_audio_memory(uint32_t type) {
    IOBufferMemoryDescriptor *m = type == ShengAudioMemoryControl ? gAudio.control.get()
        : type == ShengAudioMemoryOutput ? gAudio.outRing.get()
        : type == ShengAudioMemoryInput ? gAudio.inRing.get() : nullptr;
    if (m) m->retain();
    return m;
}

extern "C" int sheng_audio_request(uint32_t selector) {
    if (!gAudio.ready) return -1;
    if (selector == ShengAudioStartOutput) { __atomic_or_fetch(&gAudio.want, ShengAudioOutputRunning, __ATOMIC_ACQ_REL); return 0; }
    if (selector == ShengAudioStopOutput) { __atomic_and_fetch(&gAudio.want, ~ShengAudioOutputRunning, __ATOMIC_ACQ_REL); return 0; }
    if (selector == ShengAudioStartInput) { __atomic_or_fetch(&gAudio.want, ShengAudioInputRunning, __ATOMIC_ACQ_REL); return 0; }
    if (selector == ShengAudioStopInput) { __atomic_and_fetch(&gAudio.want, ~ShengAudioInputRunning, __ATOMIC_ACQ_REL); return 0; }
    return -1;
}

extern "C" void uke_audio_probe(void) {
    unsigned adsp = 0;
    if (!PE_parse_boot_argn("adsp", &adsp, sizeof adsp) || adsp < 2u) return;
    thread_t th = nullptr;
    if (kernel_thread_start(worker, nullptr, &th) == KERN_SUCCESS) thread_deallocate(th);
}
