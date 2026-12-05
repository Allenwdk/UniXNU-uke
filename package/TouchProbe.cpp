// SPDX-License-Identifier: BSD-2-Clause-Patent
// Default-off staged bring-up of the NT36532 touch controller on uke (Cliffs). `sheng-touch=<n>`:
//   1  read-only snapshot of the GCC branches, the wrap0 S4 RCG and the touch pins
//   2  vote the QUP wrap0 clocks, wait for them, configure the pins, read the GENI engine identity
//   3  GENI SPI init, program the RCG (TCXO / 1 = 19.2 MHz), reset the touch bootloader and read the chip id
//   4  host-download the firmware, start scanning and process THP frames (needs the generated firmware object)
// Every stage reports on the diagnostic page; the first failure stops the sequence. Board constants and their sources
// are in TouchBoard.h. Frame delivery is interrupt driven (the TLMM pin interrupt on GPIO 54 through the TLMM summary
// SPI) once ArmCpu's armcpu_spi_share is linked; otherwise the loop polls the frame counter.
#include <IOKit/IOService.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <string.h>
#include <libkern/c++/OSSharedPtr.h>
#include <kern/thread.h>
#include <kern/clock.h>
#include <pexpert/pexpert.h>
#include <sys/errno.h>
#include "UkePenFrames.h"
extern "C" {
// The module sources live under the build tree's drivers/ (the tree links this package as kits/uke, so a
// path relative to the package no longer reaches them); the builder adds their directories with -I.
#include "GeniSpi.h"
#include "NvtProtocol.h"
#include "NvtTouchCore.h"
#include "TouchBoard.h"
#include "SmmuBypass.h"
#include "UkeUsbBoard.h"
extern const uint8_t native_touch_firmware[] __attribute__((weak_import));
extern const uint32_t native_touch_firmware_size __attribute__((weak_import));
#ifdef UKE_TOUCH_FIRMWARE_ZLIB
#include <libkern/zlib.h>
extern const uint32_t native_touch_firmware_packed_size __attribute__((weak_import));
#endif
}

extern "C" int native_hid_pen_hover(unsigned x, unsigned y, bool inRange, bool tipDown, unsigned pressure,
                                  int tiltX, int tiltY, uint64_t sampleTicks) __attribute__((weak_import));
extern "C" bool native_hid_pen_in_range() __attribute__((weak_import));

extern "C" {
char native_touch_rows[4][120];
char native_touch_trace[8][120];
volatile uint32_t native_touch_loop_step;
volatile uint32_t native_touch_stage_req, native_touch_stage_done, native_touch_step, native_touch_frames,
    native_touch_valid, native_touch_contacts, native_touch_hid_reports;
volatile int native_touch_error;
volatile int native_touch_last_x = -1, native_touch_last_y = -1;
// Latest finger set for the HID digitizer source (see NativeHidInput); sequence is odd while being written.
volatile uint32_t native_touch_seq;
volatile uint32_t native_touch_count;
volatile int native_touch_xs[NVT_SLOTS], native_touch_ys[NVT_SLOTS], native_touch_ids[NVT_SLOTS];
// Whoever consumes the finger set (NativeHidInput) registers a function here; it is called from the thread that
// published, after the seqlock closes.
static void (*gTouchSink)(void *);
static void *gTouchSinkContext;
void native_touch_set_sink(void (*sink)(void *), void *context) {gTouchSinkContext = context; __atomic_store_n(&gTouchSink, sink, __ATOMIC_RELEASE);}
}

namespace {
#ifdef UKE_TOUCH_FIRMWARE_ZLIB
struct alignas(16) FirmwareZlibAllocation {
    size_t size;
};

voidpf firmwareZlibAlloc(voidpf, uInt count, uInt size) {
    size_t bytes;
    if (__builtin_mul_overflow(static_cast<size_t>(count), size, &bytes) ||
        __builtin_add_overflow(bytes, sizeof(FirmwareZlibAllocation), &bytes)) return Z_NULL;
    auto *allocation = static_cast<FirmwareZlibAllocation *>(IOMallocZero(bytes));
    if (!allocation) return Z_NULL;
    allocation->size = bytes;
    return allocation + 1;
}

void firmwareZlibFree(voidpf, voidpf address) {
    auto *allocation = static_cast<FirmwareZlibAllocation *>(address) - 1;
    IOFree(allocation, allocation->size);
}

bool expandTouchFirmware(uint8_t *out, uint32_t size, uint32_t packedSize) {
    z_stream stream{};
    stream.zalloc = firmwareZlibAlloc;
    stream.zfree = firmwareZlibFree;
    stream.next_in = const_cast<Bytef *>(native_touch_firmware);
    stream.avail_in = packedSize;
    stream.next_out = out;
    stream.avail_out = size;
    if (inflateInit(&stream) != Z_OK) return false;
    const int status = inflate(&stream, Z_FINISH);
    inflateEnd(&stream);
    return status == Z_STREAM_END && stream.total_out == size && stream.avail_in == 0;
}
#endif

constexpr unsigned kPenBurstFrames = 8;
constexpr unsigned kPenSamples = 4 * kPenBurstFrames;
constexpr unsigned kOtherSamples = 2;
static_assert(NVT_THP_PEN_FRAME_MAX == UKE_PEN_FRAME_CAPACITY);
static_assert(NVT_THP_HEADER_LEN == UKE_PEN_SPI_PREFIX);

struct PenStream {
    static constexpr unsigned capacity = 8;
    IOLock *lock;
    uint64_t sequence;
    uint64_t dequeuedSequence, dequeuedNs, submittedSequence;
    unsigned head, count;
    bool active;
    UkePenFrame records[capacity];
};
static PenStream *gPenStream;

void startPenStream() {
    auto *stream = static_cast<PenStream *>(IOMallocZero(sizeof(PenStream)));
    if (!stream) return;
    stream->lock = IOLockAlloc();
    if (!stream->lock) {
        IOFree(stream, sizeof(PenStream));
        return;
    }
    stream->active = true;
    __atomic_store_n(&gPenStream, stream, __ATOMIC_RELEASE);
    IOLog("UKE PEN input queue started\n");
}

void stopPenStream() {
    if (!gPenStream) return;
    IOLockLock(gPenStream->lock);
    gPenStream->active = false;
    gPenStream->count = 0;
    IOLockWakeup(gPenStream->lock, &gPenStream->count, false);
    IOLockUnlock(gPenStream->lock);
}

void streamPenFrame(const uint8_t *frame, unsigned length, uint64_t ns) {
    auto *stream = gPenStream;
    if (!stream) return;
    IOLockLock(stream->lock);
    const bool wasEmpty = stream->count == 0;
    if (stream->count == PenStream::capacity) {
        stream->head = (stream->head + 1) % PenStream::capacity;
        --stream->count;
    }
    auto &record = stream->records[(stream->head + stream->count++) % PenStream::capacity];
    record.version = UKE_PEN_FRAME_ABI;
    record.generation = 1;  // one scan session per boot in mode 4
    record.sequence = ++stream->sequence;
    record.continuous_ns = ns;
    record.length = length;
    memcpy(record.bytes, frame, length);
    if (wasEmpty) IOLockWakeup(stream->lock, &stream->count, true);
    IOLockUnlock(stream->lock);
}
struct PenCapture {
    struct Sample {
        uint64_t ns;
        unsigned counter;
        unsigned length;
        uint8_t bytes[NVT_THP_PEN_FRAME_MAX];
    } samples[kPenSamples + kOtherSamples];
    unsigned count;
    unsigned penFrames;
    unsigned otherFrames;
    uint64_t nextBurstNs;
    bool observedType[256];
    bool observedPayloadType[256];
};
PenCapture *gPenCapture;

uint64_t penCaptureTime() {
    uint64_t ns;
    absolutetime_to_nanoseconds(mach_continuous_time(), &ns);
    return ns;
}

bool isPenType(unsigned type) {return type == 17 || type == 29;}

void capturePenFrame(PenCapture &capture, const uint8_t *frame, unsigned length, uint64_t ns) {
    const unsigned type = nvt_frame_type(frame);
    const unsigned payloadType = frame[NVT_THP_HEADER_LEN + 56];
    const unsigned counter = nvt_frame_counter(frame);
    if (!capture.observedType[type] || !capture.observedPayloadType[payloadType]) {
        capture.observedType[type] = true;
        capture.observedPayloadType[payloadType] = true;
        IOLog("UKE PEN header %u %u %u\n", counter, type, payloadType);
    }
    if (isPenType(type) || isPenType(payloadType)) {
        if (capture.penFrames == kPenSamples || ns < capture.nextBurstNs) return;
        if (++capture.penFrames % kPenBurstFrames == 0)
            capture.nextBurstNs = ns + UINT64_C(1000000000);
    } else {
        if (type == 2 || type == 4 || capture.otherFrames == kOtherSamples) return;
        ++capture.otherFrames;
    }
    const unsigned index = __atomic_load_n(&capture.count, __ATOMIC_RELAXED);
    auto &sample = capture.samples[index];
    sample.ns = ns;
    sample.counter = counter;
    sample.length = length;
    memcpy(sample.bytes, frame, length);
    __atomic_store_n(&capture.count, index + 1, __ATOMIC_RELEASE);
}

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

// The serial engine's DMA master reads and writes two 64 KiB buffers. The apps SMMU is firmware-managed; the stream gets the
// same pass-through mapping the UFS driver uses, so the engine addresses physical memory. Caches are maintained explicitly:
// the DT marks the wrapper dma-coherent, but whether bypass traffic snoops is not assumed.
constexpr size_t kDmaBytes = 64 * 1024;
void cacheRange(void *p, size_t len, int op) {   // 0 clean, 1 clean+invalidate, 2 invalidate
    uint64_t ctr;
    __asm__ volatile("mrs %0, ctr_el0" : "=r"(ctr));
    size_t line = 4u << ((ctr >> 16) & 15);
    uintptr_t a = reinterpret_cast<uintptr_t>(p) & ~(line - 1), end = reinterpret_cast<uintptr_t>(p) + len;
    for (; a < end; a += line) {
        if (op == 0) __asm__ volatile("dc cvac, %0" :: "r"(a) : "memory");
        else if (op == 1) __asm__ volatile("dc civac, %0" :: "r"(a) : "memory");
        else __asm__ volatile("dc ivac, %0" :: "r"(a) : "memory");
    }
    __asm__ volatile("dsb sy" ::: "memory");
}
void dmaClean(void *, void *p, size_t len) {cacheRange(p, len, 0);}
void dmaCleanInval(void *, void *p, size_t len) {cacheRange(p, len, 1);}
void dmaInval(void *, void *p, size_t len) {cacheRange(p, len, 2);}
uint32_t smmuRd(void *ctx, unsigned o) {return rd32(reinterpret_cast<uintptr_t>(ctx), o);}
void smmuWr(void *ctx, unsigned o, uint32_t v) {wr32(reinterpret_cast<uintptr_t>(ctx), o, v);}

uint32_t ioRd(void *ctx, uint32_t reg) {return rd32(reinterpret_cast<uintptr_t>(ctx), reg);}
void ioWr(void *ctx, uint32_t reg, uint32_t value) {wr32(reinterpret_cast<uintptr_t>(ctx), reg, value);}
int smmuErrorCode(const char *e) {
    static const char *const names[] = {"SMMU AArch64 stage 1 unsupported", "DMA exceeds SMMU address width", "unsupported SMMU geometry",
        "conflicting stream mapping", "reserved context bank is not a bypass bank", "no free stream-match group",
        "SMMU bypass bank readback", "SMMU stream context readback", "SMMU stream mapping readback"};
    for (unsigned i = 0; i < sizeof names / sizeof *names; ++i) if (strcmp(e, names[i]) == 0) return static_cast<int>(i) + 1;
    return 99;
}

// The SPI core polls its status registers with a 1 us wait between reads. IODelay blocks the thread for even that
// (upstream sheng int-182: the touch thread was the busiest non-idle kernel thread at 0.17 core, its samples all in
// geni_spi_transfer's polls). A wait this short spins on the counter instead.
void ioDelayUs(void *, unsigned us) {
    if (us > 50) {IODelay(us); return;}
    uint64_t frequency = 0, start = 0, now = 0;
    __asm__ volatile("mrs %0, cntfrq_el0" : "=r"(frequency));
    __asm__ volatile("isb\n\tmrs %0, cntpct_el0" : "=r"(start));
    const uint64_t ticks = (frequency ? frequency : 19200000) * us / 1000000 + 1;
    do {__asm__ volatile("isb\n\tmrs %0, cntpct_el0" : "=r"(now));} while (now - start < ticks);
}

struct Session {
    Region gccLow, gccS4, gccHalt, gccVote, tlmmIrq, tlmmSpi, wrapper, se, smmu;
    IOBufferMemoryDescriptor *dmaMem;
    uint64_t dmaPhys;
    int smmuSlot, smmuBank, smmuErr;
    // First transfers as seen on the wire (tx = bytes the driver sent, rx = bytes the engine returned), and the identification
    // result per SPI mode tried.
    unsigned traceN;
    uint32_t traceLen[8];
    uint8_t traceTx[8][8], traceRx[8][10];
    unsigned modeTried, modeUsed;
    // Last six transfers (ring) and the firmware being downloaded, for failures after identification.
    unsigned ringN;
    uint32_t ringLen[6];
    uint8_t ringTx[6][8], ringRx[6][8];
    unsigned fwParts, fwCasc, fwIlm, fwDlm, fwSize;
    // Frame loop evidence.
    uint32_t reads, bad, irqHigh, irqSeen, irqIdle, peeks, fresh, lastType;
    uint8_t head[24], thp[24];
    int mn, mx;
    int loopRc = 99;                  // engine loopback self-test (99 = not run)
    uint8_t loopRx[16];
    uint32_t loopTxIn, loopRxIn;
    uint8_t loopRxLate[8];
    uint32_t reg[16];                  // engine registers read back after the loopback transfer (what the writes left behind)
    uint8_t modeId[4][6];
    int modeRc[4];
    struct geni_spi spi;
    uint8_t *tx = nullptr, *rx = nullptr, *frame = nullptr;
    int16_t *matrix = nullptr;       // 4.8 KB touch matrix (heap: kernel thread stacks are 16 KiB)
    struct nvt_chip chip;
    struct nvt_bus bus;
    struct nvt_touch_core *core = nullptr;
    uint32_t vals[40];
    int lastRc = 0;
    uint32_t lastLen = 0, xIrq = 0, xGeni = 0, xTx = 0, xRx = 0;
    // The wrap0 S4 RCG state (uke programs it; sheng's wrap1 equivalent was DFS-managed and only read).
    uint32_t rcgCmd = 0, rcgCfg = 0, rcgM = 0, rcgN = 0, rcgD = 0;
    uint64_t rcgHz = 0;
    unsigned div = 0;
    uint64_t actualHz = 0;
};

int busXfer(void *ctx, const uint8_t *tx, uint8_t *rx, size_t len) {
    Session *s = static_cast<Session *>(ctx);
    int rc = geni_spi_transfer(&s->spi, tx, rx, len, 0);
    {
        unsigned i = s->ringN++ % 6;
        s->ringLen[i] = static_cast<uint32_t>(len);
        for (unsigned k = 0; k < 8; ++k) {
            s->ringTx[i][k] = (tx && k < len) ? tx[k] : 0;
            s->ringRx[i][k] = (rx && k < len && !rc) ? rx[k] : 0;
        }
    }
    if (!rc && s->traceN < 8) {
        unsigned i = s->traceN++;
        s->traceLen[i] = static_cast<uint32_t>(len);
        for (unsigned k = 0; k < 8 && k < len && tx; ++k) s->traceTx[i][k] = tx[k];
        for (unsigned k = 0; k < 10 && k < len && rx; ++k) s->traceRx[i][k] = rx[k];
    }
    if (rc) {   // keep the engine state of the first failure
        if (!s->lastRc) {
            s->lastRc = rc;
            s->lastLen = static_cast<uint32_t>(len);
            // Registers read by the driver just before it cancelled the command (reading them here would show the
            // post-recovery state).
            s->xIrq = s->spi.snap_irq;
            s->xGeni = s->spi.snap_status;
            s->xTx = s->spi.snap_txfs;
            s->xRx = s->spi.snap_rxfs;
        }
    }
    return rc;
}
void busDelay(void *, unsigned ms) {IOSleep(ms);}

void fail(unsigned step, int code) {
    if (!native_touch_error) {native_touch_step = step; native_touch_error = code ? code : -1;}
    IOLog("UKE TCH: fail step %u code %d\n", step, code);
}

void rows(const Session &s);
void mark(const Session &s, unsigned step) {native_touch_step = step; rows(s);}

// snprintf returns the length it would have written, so a running offset must be clamped before the next append.
struct Out {
    char *p; size_t cap, n;
    void add(const char *fmt, unsigned a = 0, unsigned b = 0) {
        if (n + 1 >= cap) return;
        int w = snprintf(p + n, cap - n, fmt, a, b);
        if (w < 0) return;
        n = (n + static_cast<size_t>(w) >= cap) ? cap - 1 : n + static_cast<size_t>(w);
    }
    void hex(uint8_t v) {add("%02x", v);}
};

void traceRows(const Session &s) {
    for (unsigned r = 0; r < 2; ++r) {
        Out o = {native_touch_trace[r], sizeof native_touch_trace[r], 0};
        o.p[0] = 0;
        o.add("TCH xfer");
        for (unsigned j = 0; j < 2; ++j) {
            unsigned i = r * 2 + j;
            if (i >= s.traceN) break;
            o.add(" #%u len%u tx", i, s.traceLen[i]);
            for (unsigned k = 0; k < 8 && k < s.traceLen[i]; ++k) o.hex(s.traceTx[i][k]);
            o.add(" rx");
            for (unsigned k = 0; k < 10 && k < s.traceLen[i]; ++k) o.hex(s.traceRx[i][k]);
            o.add(" |");
        }
    }
    const struct nvt_chip &c = s.chip;
    Out v = {native_touch_trace[2], sizeof native_touch_trace[2], 0};
    v.p[0] = 0;
    v.add("TCH sram-readback ilm bad%u", c.sram_bad[0]);
    v.add(" first%d", static_cast<unsigned>(c.sram_first_bad[0]));
    v.add(" crc%08x", c.sram_crc[0]);
    v.add(" | dlm bad%u", c.sram_bad[1]);
    v.add(" first%d", static_cast<unsigned>(c.sram_first_bad[1]));
    v.add(" crc%08x", c.sram_crc[1]);
    Out f = {native_touch_trace[3], sizeof native_touch_trace[3], 0};
    f.p[0] = 0;
    f.add("TCH frames lp%u", native_touch_loop_step);
    f.add(" peek%u", s.peeks);
    f.add(" new%u", s.fresh);
    f.add(" type%u", s.lastType);
    f.add(" reads%u", s.reads);
    f.add(" bad%u", s.bad);
    f.add(" irq%u", s.irqHigh);
    f.add(" seen%u", s.irqSeen);
    f.add(" min%d", static_cast<unsigned>(s.mn));
    f.add(" max%d head", static_cast<unsigned>(s.mx));
    for (unsigned k = 0; k < 24; ++k) f.hex(s.head[k]);
    Out d = {native_touch_trace[4], sizeof native_touch_trace[4], 0};
    d.p[0] = 0;
    d.add("TCH dl try%u", c.dl_attempt);
    d.add(" stage%u", c.dl_stage);
    d.add(" rc%d", static_cast<unsigned>(c.dl_rc));
    d.add(" wait%02x", c.dl_wait_value);
    d.add(" polls%u rst", c.dl_polls);
    for (unsigned k = 0; k < 5; ++k) d.hex(c.dl_reset_state[k]);
    d.add(" fw parts%u", s.fwParts);
    d.add(" casc%u", s.fwCasc);
    d.add(" ilm%u", s.fwIlm);
    d.add(" dlm%u", s.fwDlm);
    for (unsigned r = 0; r < 2; ++r) {
        Out o = {native_touch_trace[5 + r], sizeof native_touch_trace[5 + r], 0};
        o.p[0] = 0;
        o.add("TCH last");
        for (unsigned j = 0; j < 2; ++j) {
            unsigned k = r * 2 + j;                       // last four, oldest first
            if (s.ringN < 4 && k >= s.ringN) break;
            unsigned seq = s.ringN >= 4 ? s.ringN - 4 + k : k;
            unsigned i = seq % 6;
            o.add(" #%u len%u tx", seq, s.ringLen[i]);
            for (unsigned q = 0; q < 8 && q < s.ringLen[i]; ++q) o.hex(s.ringTx[i][q]);
            o.add(" rx");
            for (unsigned q = 0; q < 8 && q < s.ringLen[i]; ++q) o.hex(s.ringRx[i][q]);
            o.add(" |");
        }
    }
    Out t = {native_touch_trace[7], sizeof native_touch_trace[7], 0};
    t.p[0] = 0;
    t.add("TCH thp-header");
    for (unsigned q = 0; q < 24; ++q) t.hex(s.thp[q]);
}

void rows(const Session &s) {
    traceRows(s);
    const uint32_t *v = s.vals;
    snprintf(native_touch_rows[0], sizeof native_touch_rows[0],
        "TCH s%u/%u st%u e%d vote%08x h%08x %08x %08x %08x %08x gp%08x rc%08x",
        native_touch_stage_done, native_touch_stage_req, native_touch_step, native_touch_error,
        v[0], v[1], v[2], v[3], v[4], v[5], v[6], v[7]);
    snprintf(native_touch_rows[1], sizeof native_touch_rows[1],
        "TCH p%08x %08x %08x %08x irq%08x wr%08x fw%08x if%08x hw%08x d%u %uHz",
        v[9], v[10], v[11], v[12], v[13], v[14], v[15], v[16], v[17], s.div, (unsigned)s.actualHz);
    snprintf(native_touch_rows[2], sizeof native_touch_rows[2],
        "TCH id%02x%02x%02x%02x%02x%02x %.8s v%02x p%04x %ux%u fr%u ok%u c%u %d,%d hid%u",
        s.chip.id[0], s.chip.id[1], s.chip.id[2], s.chip.id[3], s.chip.id[4], s.chip.id[5],
        s.chip.map ? s.chip.map->name : "-", v[18], v[19], v[20], v[21], native_touch_frames, native_touch_valid,
        native_touch_contacts, native_touch_last_x, native_touch_last_y, native_touch_hid_reports);
    snprintf(native_touch_rows[3], sizeof native_touch_rows[3],
        "TCH xf rc%d n%u ev%08x gs%08x tx%08x rx%08x dma t%x r%x ti%x ri%x sm%d/%d/e%d pa%llx",
        s.lastRc, s.lastLen, s.xIrq, s.xGeni, s.xTx, s.xRx, s.spi.snap_dma_tx, s.spi.snap_dma_rx, s.spi.snap_dma_txin,
        s.spi.snap_dma_rxin, s.smmuSlot, s.smmuBank, s.smmuErr, (unsigned long long)s.dmaPhys);
}

void publish(unsigned count, const nvt_contact *c) {
    native_touch_seq = native_touch_seq + 1;
    __asm__ volatile("dmb ish" ::: "memory");
    native_touch_count = count;
    for (unsigned i = 0; i < count && i < NVT_SLOTS; ++i) {
        native_touch_xs[i] = c[i].x;
        // Same chip family and 60x40 matrix as sheng, whose panel photograph showed Y mirrored; flip from the other
        // edge until an on-device verdict on uke's panel says otherwise.
        native_touch_ys[i] = c[i].y < 0 ? c[i].y : (TB_TOUCH_AXIS_MAX_Y - (c[i].y > TB_TOUCH_AXIS_MAX_Y ? TB_TOUCH_AXIS_MAX_Y : c[i].y));
        native_touch_ids[i] = c[i].tracking_id;
    }
    __asm__ volatile("dmb ish" ::: "memory");
    native_touch_seq = native_touch_seq + 1;
    if (void (*sink)(void *) = __atomic_load_n(&gTouchSink, __ATOMIC_ACQUIRE)) sink(gTouchSinkContext);
}

bool snapshot(Session &s) {
    mark(s, 1);
    if (!mapRegion(TB_GCC_BASE + 0x0000, 0x1000, s.gccLow) || !mapRegion(TB_GCC_BASE + 0x18000, 0x1000, s.gccS4) ||
        !mapRegion(TB_GCC_BASE + 0x23000, 0x1000, s.gccHalt) || !mapRegion(TB_GCC_BASE + 0x52000, 0x1000, s.gccVote) ||
        !mapRegion(TB_TLMM_BASE + tb_tlmm_ctl(TB_GPIO_IRQ), 0x1000, s.tlmmIrq) ||
        !mapRegion(TB_TLMM_BASE + tb_tlmm_ctl(TB_GPIO_SPI_MISO), 4 * TB_GPIO_STRIDE, s.tlmmSpi)) {
        fail(1, -12);
        return false;
    }
    uint32_t *v = s.vals;
    v[0] = rd32(s.gccVote.va, TB_GCC_VOTE_ENABLE & 0xfff);
    v[1] = rd32(s.gccHalt.va, TB_HALT_M_AHB & 0xfff);
    v[2] = rd32(s.gccHalt.va, TB_HALT_S_AHB & 0xfff);
    v[3] = rd32(s.gccHalt.va, TB_HALT_CORE & 0xfff);
    v[4] = rd32(s.gccHalt.va, TB_HALT_CORE_2X & 0xfff);
    v[5] = rd32(s.gccS4.va, TB_HALT_S4 & 0xfff);
    v[6] = rd32(s.gccVote.va, TB_GCC_GPLL0_ENABLE & 0xfff);
    v[7] = rd32(s.gccS4.va, (TB_S4_RCG + TB_RCG_CMD) & 0xfff);
    s.rcgCfg = rd32(s.gccS4.va, (TB_S4_RCG + TB_RCG_CFG) & 0xfff);
    s.rcgM = rd32(s.gccS4.va, (TB_S4_RCG + TB_RCG_M) & 0xfff);
    s.rcgN = rd32(s.gccS4.va, (TB_S4_RCG + TB_RCG_N) & 0xfff);
    s.rcgD = rd32(s.gccS4.va, (TB_S4_RCG + TB_RCG_D) & 0xfff);
    v[8] = s.rcgCfg;
    s.rcgHz = tb_rcg_hz(s.rcgCfg, s.rcgM, s.rcgN);
    for (unsigned i = 0; i < 4; ++i) v[9 + i] = rd32(s.tlmmSpi.va, i * TB_GPIO_STRIDE);
    v[13] = rd32(s.tlmmIrq.va, 4);
    return true;
}

bool enable(Session &s) {
    mark(s, 2);
    // GPLL0 feeds the QUP branches but is a fixed Lucid OLE PLL (always on): vote the shared bit and only record the
    // word, there is no mode register to gate on. The SE clock itself comes from TCXO (configureClock).
    wr32(s.gccVote.va, TB_GCC_GPLL0_ENABLE & 0xfff, rd32(s.gccVote.va, TB_GCC_GPLL0_ENABLE & 0xfff) | 1u);
    {
        AppsSmmuLock lock;
        wr32(s.gccVote.va, TB_GCC_VOTE_ENABLE & 0xfff, rd32(s.gccVote.va, TB_GCC_VOTE_ENABLE & 0xfff) | TB_VOTE_ALL);
    }
    // The AHB branches have hardware clock gating (bit 1) and show CLK_OFF while idle, so only branches without that
    // bit must have CLK_OFF clear.
    auto running = [](uint32_t cbcr) {return !(cbcr & TB_CBCR_CLK_OFF) || (cbcr & 2u);};
    bool ok = false;
    for (unsigned i = 0; i < 2000 && !ok; ++i) {
        ok = running(rd32(s.gccHalt.va, TB_HALT_M_AHB & 0xfff)) && running(rd32(s.gccHalt.va, TB_HALT_S_AHB & 0xfff)) &&
             !(rd32(s.gccHalt.va, TB_HALT_CORE & 0xfff) & TB_CBCR_CLK_OFF) &&
             !(rd32(s.gccHalt.va, TB_HALT_CORE_2X & 0xfff) & TB_CBCR_CLK_OFF) &&
             !(rd32(s.gccS4.va, TB_HALT_S4 & 0xfff) & TB_CBCR_CLK_OFF);
        if (!ok) IODelay(10);
    }
    s.vals[0] = rd32(s.gccVote.va, TB_GCC_VOTE_ENABLE & 0xfff);
    s.vals[1] = rd32(s.gccHalt.va, TB_HALT_M_AHB & 0xfff);
    s.vals[2] = rd32(s.gccHalt.va, TB_HALT_S_AHB & 0xfff);
    s.vals[3] = rd32(s.gccHalt.va, TB_HALT_CORE & 0xfff);
    s.vals[4] = rd32(s.gccHalt.va, TB_HALT_CORE_2X & 0xfff);
    s.vals[5] = rd32(s.gccS4.va, TB_HALT_S4 & 0xfff);
    if (!ok) {fail(2, -110); return false;}   // never touch the engine without running clocks
    const uint32_t cfg = tb_pin_cfg(TB_FUNC_QUP0_SE4, TB_DRIVE_6MA);
    for (unsigned i = 0; i < 4; ++i) wr32(s.tlmmSpi.va, i * TB_GPIO_STRIDE, cfg);
    for (unsigned i = 0; i < 4; ++i) s.vals[9 + i] = rd32(s.tlmmSpi.va, i * TB_GPIO_STRIDE);
    mark(s, 3);   // the next accesses touch the engine: if the page freezes here, the engine access hung
    if (!mapRegion(TB_QUP_WRAPPER_BASE, 0x2000, s.wrapper) || !mapRegion(TB_SE_BASE, TB_SE_SIZE, s.se)) {fail(3, -12); return false;}
    s.spi.se = (struct geni_io){reinterpret_cast<void *>(s.se.va), ioRd, ioWr, ioDelayUs};
    s.spi.wrapper = (struct geni_io){reinterpret_cast<void *>(s.wrapper.va), ioRd, ioWr, ioDelayUs};
    mark(s, 31);   // first engine register read
    int r = geni_spi_read_info(&s.spi);
    s.vals[14] = s.spi.info.qup_hw_version;
    s.vals[15] = s.spi.info.fw_revision;
    s.vals[16] = s.spi.info.if_disable;
    s.vals[17] = s.spi.info.hw_param0;
    if (r) {fail(3, r); return false;}
    return true;
}

bool prepareDma(Session &s) {
    mark(s, 41);
    s.dmaMem = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(kernel_task, static_cast<IOOptionBits>(kIODirectionInOut) | static_cast<IOOptionBits>(kIOMemoryPhysicallyContiguous),
                                                               2 * kDmaBytes, 0xfffffff000ULL);
    if (!s.dmaMem || s.dmaMem->prepare() != kIOReturnSuccess) {fail(41, -12); return false;}
    mark(s, 42);
    addr64_t seg_len = 0;
    s.dmaPhys = s.dmaMem->getPhysicalSegment(0, &seg_len);
    uint8_t *virt = static_cast<uint8_t *>(s.dmaMem->getBytesNoCopy());
    if (!virt || !s.dmaPhys || seg_len < 2 * kDmaBytes) {fail(42, -14); return false;}
    // Cached allocation (kIOMapInhibitCache on RAM above 4 GiB panics in phystokv_range: the cache-attribute path truncates the
    // page number to 32 bits), so the engine's view is made coherent with explicit cache maintenance.
    memset(virt, 0, 2 * kDmaBytes);
    cacheRange(virt, 2 * kDmaBytes, 1);
    if (!mapRegion(TB_APPS_SMMU_BASE, TB_APPS_SMMU_SIZE, s.smmu)) {fail(43, -12); return false;}
    mark(s, 43);
    {
        AppsSmmuLock guard;
        struct smmu_io io = {reinterpret_cast<void *>(s.smmu.va), smmuRd, smmuWr};
        struct smmu_plan plan = smmu_plan_bypass(&io, TB_QUP_SMMU_SID, s.dmaPhys, 2 * kDmaBytes);
        s.smmuSlot = static_cast<int>(plan.slot); s.smmuBank = static_cast<int>(plan.bank);
        if (plan.error) {s.smmuErr = smmuErrorCode(plan.error); fail(43, -100 - s.smmuErr); return false;}
        const char *e = smmu_configure_bypass(&io, &plan, TB_QUP_SMMU_SID);
        if (e) {s.smmuErr = smmuErrorCode(e); fail(44, -100 - s.smmuErr); return false;}
    }
    s.spi.use_dma = 1;
    s.spi.dma.ctx = nullptr;
    s.spi.dma.clean = dmaClean;
    s.spi.dma.clean_inval = dmaCleanInval;
    s.spi.dma.inval = dmaInval;
    s.spi.dma.tx_virt = virt;
    s.spi.dma.rx_virt = virt + kDmaBytes;
    s.spi.dma.tx_phys = s.dmaPhys;
    s.spi.dma.rx_phys = s.dmaPhys + kDmaBytes;
    s.spi.dma.size = kDmaBytes;
    return true;
}

bool openBus(Session &s, unsigned hz) {
    mark(s, 4);
    s.spi.poll_limit = 400000;
    s.spi.poll_only = 2;             // keep the top-level IRQ enable: the status registers must stay visible to the poll
    // FIFO_IF_DISABLE=1 hardware (like sheng's v53-v55 engine) cannot use FIFO transfers if the register that controls
    // it aborts on access; the SE DMA engine is the host-visible path then.
    if (s.spi.info.fifo_disabled && !prepareDma(s)) return false;
    int r = geni_spi_init(&s.spi);
    if (r) {fail(4, r); return false;}
    (void)hz;
    return true;
}

bool configureClock(Session &s, unsigned hz) {
    mark(s, 5);
    // The wrap0 S4 source is a plain freq_tbl RCG on Cliffs (sheng's wrap1 equivalent is DFS-managed, this one is not),
    // so the probe programs it itself: the F(19200000, P_BI_TCXO, 1, 0, 0) entry of gcc-cliffs.c, giving an exact
    // 19.2 MHz SE source with no GPLL0 dependency. GENI_CLK_SEL stays 0 (the RCG output; no DFS levels to select).
    wr32(s.gccS4.va, (TB_S4_RCG + TB_RCG_M) & 0xfff, 0);
    wr32(s.gccS4.va, (TB_S4_RCG + TB_RCG_N) & 0xfff, 0);
    wr32(s.gccS4.va, (TB_S4_RCG + TB_RCG_D) & 0xfff, 0);
    wr32(s.gccS4.va, (TB_S4_RCG + TB_RCG_CFG) & 0xfff, tb_rcg_cfg(TB_RCG_SRC_TCXO, 1, 0));
    wr32(s.gccS4.va, (TB_S4_RCG + TB_RCG_CMD) & 0xfff, 1u);   // CFG_UPDATE, clears itself once applied
    for (unsigned i = 0; i < 2000 && (rd32(s.gccS4.va, (TB_S4_RCG + TB_RCG_CMD) & 0xfff) & 1u); ++i) IODelay(10);
    s.rcgCmd = rd32(s.gccS4.va, (TB_S4_RCG + TB_RCG_CMD) & 0xfff);
    s.rcgCfg = rd32(s.gccS4.va, (TB_S4_RCG + TB_RCG_CFG) & 0xfff);
    s.rcgM = rd32(s.gccS4.va, (TB_S4_RCG + TB_RCG_M) & 0xfff);
    s.rcgN = rd32(s.gccS4.va, (TB_S4_RCG + TB_RCG_N) & 0xfff);
    s.rcgD = rd32(s.gccS4.va, (TB_S4_RCG + TB_RCG_D) & 0xfff);
    s.vals[7] = s.rcgCmd;
    s.vals[8] = s.rcgCfg;
    s.rcgHz = tb_rcg_hz(s.rcgCfg, s.rcgM, s.rcgN);
    if (s.rcgCmd & 1u) {fail(5, -110); return false;}          // the update never completed
    if (s.rcgHz != TB_SCLK_HZ) {fail(5, -22); return false;}   // readback must decode to the programmed rate
    // The divider arithmetic lives in the GENI library; clk_sel 0 is the RCG output.
    int r = geni_spi_set_clock(&s.spi, hz, static_cast<unsigned>(TB_SCLK_HZ), 0);
    if (r) {fail(5, r); return false;}
    const uint64_t denom = static_cast<uint64_t>(s.spi.oversampling) * hz;
    s.div = static_cast<unsigned>((TB_SCLK_HZ + denom - 1) / denom);
    s.actualHz = TB_SCLK_HZ / (static_cast<uint64_t>(s.spi.oversampling) * s.div);
    r = geni_spi_setup(&s.spi, TB_SPI_MODE, 0);
    if (r) {fail(5, r); return false;}
    return true;
}
}  // namespace

// The touch interrupt (GPIO 54): registers per pin at TLMM + 0x1000 * pin, as pinctrl-msm.c / pinctrl-cliffs.c define
// them: +0x4 IN_OUT (bit 0 the level), +0x8 INTR_CFG (bit 0 enable, bit 1 polarity, bits 3:2 detection 0 level /
// 1 rising / 2 falling / 3 both, bit 4 raw status enable, bits 10:8 target, 3 = the application processor), +0xc
// INTR_STATUS (bit 0; acknowledged by writing 0). All TLMM pin interrupts share the summary SPI 208
// (uke-live.dts pinctrl@f000000 interrupts = <0 0xd0 4>), INTID 240.
extern "C" int armcpu_spi_share(uint32_t, void (*)(void *), void *) __attribute__((weak_import));
extern "C" {
volatile uint32_t native_touch_cost[9];
volatile uint32_t native_touch_doze[4];
}
static void touchCostAdd(unsigned slot, uint64_t from) {
    uint64_t ns;
    absolutetime_to_nanoseconds(mach_absolute_time() - from, &ns);
    native_touch_cost[slot] = native_touch_cost[slot] + static_cast<uint32_t>(ns / 1000);
}
extern "C" {volatile uint32_t native_touch_irq_stats[4];}   // [0] 0 not armed, 1 armed, 2 attach failed, [1] interrupts, [2] spurious, [3] attach status
extern "C" {
extern volatile uint32_t native_hid_input_events[8];      // [2] device start, [3] driver check, [6] touch reports
extern volatile uint32_t native_hid_input_results[8];     // [3] 1 = IOHIDEventDriver attached, [6] last handleReport result
extern volatile uint32_t native_touch_edge_stats[4];      // [0] edge hook installed, [1] contacts begun, [2] begun at an edge
}
// BootProgress's on-screen row, weak: the GPU defconfig builds without that archive and then this no-op wins.
extern "C" __attribute__((weak)) void native_progress_touch_line(const char *) {}
// Upstream NativeHidInput's button sink, weak no-op here: uke has no PMIC button source yet.
// ButtonProbe now supplies the strong native_buttons_set_sink registration hook.
extern "C" {
extern volatile uint32_t native_hid_stage, native_hid_resource_found;   // HidInputProbe: where the HID gate stopped
extern volatile int native_hid_load_status, native_hid_matching_load_status;
extern volatile int native_hid_input_meta_status;
extern volatile uint32_t native_hid_class_sizes[5];                     // [4] must equal 208 for the device to be created
extern volatile uint64_t native_hid_input_object;
}
static volatile uint32_t gTouchIrqEvents;
static volatile uint32_t *gTouchPin;
static uint32_t gTouchIrqCfg;
static void touchIrq(void *) {
    if (!(gTouchPin[0xc / 4] & 1)) {native_touch_irq_stats[2] = native_touch_irq_stats[2] + 1; return;}
    gTouchPin[0xc / 4] = 0;
    native_touch_irq_stats[1] = native_touch_irq_stats[1] + 1;
    __atomic_fetch_add(&gTouchIrqEvents, 1, __ATOMIC_RELEASE);
    thread_wakeup((event_t)&gTouchIrqEvents);
}
static bool armTouchIrq(Session &s) {
    gTouchPin = reinterpret_cast<volatile uint32_t *>(s.tlmmIrq.va);
    uint32_t cfg = gTouchPin[0x8 / 4];
    cfg &= ~((7u << TB_TLMM_INTR_TARGET_BIT) | (3u << 2) | (1u << 1) | 1u);
    cfg |= (TB_TLMM_INTR_TARGET_APPS << TB_TLMM_INTR_TARGET_BIT) | (1u << 2) | (1u << 1) | (1u << 4);   // application processor, rising edge, polarity high, raw status on
    gTouchIrqCfg = cfg;
    gTouchPin[0x8 / 4] = cfg;
    gTouchPin[0xc / 4] = 0;
    __asm__ volatile("dsb sy" ::: "memory");
    if (!armcpu_spi_share) {
        native_touch_irq_stats[0] = 2; native_touch_irq_stats[3] = 0xffff;
        IOLog("UKE TCH: irq no-attach cfg%08x ctl%08x io%08x st%08x\n",
              gTouchPin[0x8 / 4], gTouchPin[0], gTouchPin[1], gTouchPin[0xc / 4]);
        return false;
    }
    // Bluetooth RX wake is another pin on this level-triggered summary.
    const int rc = armcpu_spi_share(TB_TLMM_INTID, touchIrq, nullptr);
    native_touch_irq_stats[3] = (uint32_t)rc;
    if (!rc) {gTouchPin[0x8 / 4] = cfg | 1u; native_touch_irq_stats[0] = 1;}   // enable last
    else native_touch_irq_stats[0] = 2;
    // One shot: the register state the handler will see, so a silent line is distinguishable from a
    // misrouted target (ctl mux must be 0 = GPIO, cfg bits 10:8 must be 3 = AP).
    IOLog("UKE TCH: irq %s intid%u rc%d cfg%08x ctl%08x io%08x st%08x\n",
          rc ? "attach-failed" : "armed", TB_TLMM_INTID, rc,
          gTouchPin[0x8 / 4], gTouchPin[0], gTouchPin[1], gTouchPin[0xc / 4]);
    return rc == 0;
}
static void setTouchIrqEnabled(bool enable) {
    if (!gTouchPin) return;
    if (enable) {
        gTouchPin[0x8 / 4] = gTouchIrqCfg;
        gTouchPin[0xc / 4] = 0;
        __asm__ volatile("dsb sy" ::: "memory");
        gTouchPin[0x8 / 4] = gTouchIrqCfg | 1u;
        __asm__ volatile("dsb sy" ::: "memory");
    } else {
        gTouchPin[0x8 / 4] = gTouchIrqCfg & ~(1u | (1u << 4));
        gTouchPin[0xc / 4] = 0;
        __asm__ volatile("dsb sy" ::: "memory");
    }
}

static void touchThread(void *, wait_result_t) {
    thread_set_thread_name(current_thread(), "sheng-touch");
    Session *s = static_cast<Session *>(IOMallocType(Session));
    if (!s) {fail(0, -12); return;}
    bzero(s, sizeof *s);
    unsigned stage = native_touch_stage_req, hz = TB_SPI_DEFAULT_HZ;
    PE_parse_boot_argn("sheng-touch-hz", &hz, sizeof hz);
    if (hz < 100000 || hz > TB_SPI_MAX_HZ) hz = TB_SPI_DEFAULT_HZ;
    do {
        IOLog("UKE TCH: thread start stage %u\n", stage);
        if (!snapshot(*s)) break;
        IOLog("UKE TCH: snapshot done st%u e%d vote%08x irq%08x rc%08x\n",
              native_touch_stage_done, native_touch_error, s->vals[0], s->vals[13], s->rcgCfg);
        native_touch_stage_done = 1;
        rows(*s);
        if (stage < 2) break;
        if (!enable(*s)) break;
        IOLog("UKE TCH: clocks+pins ok wr%08x fw%08x\n", s->vals[14], s->vals[15]);
        native_touch_stage_done = 2;
        rows(*s);
        if (stage < 3) break;
        if (!openBus(*s, hz) || !configureClock(*s, hz)) break;
        IOLog("UKE TCH: geni+rcg ok rcg%08x %lluHz d%u\n", s->rcgCfg, (unsigned long long)s->rcgHz, s->div);
        s->tx = static_cast<uint8_t *>(IOMalloc(NVT_TRANSFER_LEN + 8));
        s->rx = static_cast<uint8_t *>(IOMalloc(NVT_READ_MAX + 2));
        s->frame = static_cast<uint8_t *>(IOMalloc(NVT_THP_PEN_FRAME_MAX));
        s->matrix = static_cast<int16_t *>(IOMalloc(NVT_NODES * sizeof(int16_t)));
        if (!s->tx || !s->rx || !s->frame || !s->matrix) {fail(6, -12); break;}
        s->bus = (struct nvt_bus){s, busXfer, busDelay};
        s->chip = {};
        s->chip.bus = &s->bus;
        s->chip.scratch = s->tx;
        s->chip.rxbuf = s->rx;
        mark(*s, 7);
        // SPI mode: sheng-touch-mode=0..3 forces one; otherwise sweep until the chip id matches (the board DT gives no
        // spi-cpha/spi-cpol, i.e. mode 0, so this is a hardware cross-check rather than a guess).
        // Engine loopback: MOSI is fed back to MISO inside the controller, so this isolates the DMA, packing and clock path
        // from the touch chip.
        {
            static const uint8_t pattern[16] = {0x11, 0x22, 0x33, 0x44, 0x55, 0x66, 0x77, 0x88, 0x99, 0xaa, 0xbb, 0xcc, 0xdd, 0xee, 0xff, 0x00};
            {volatile uint8_t *pre = s->spi.dma.rx_virt; for (unsigned k = 0; k < 64; ++k) pre[k] = 0x5a;}
            geni_spi_setup(&s->spi, GENI_SPI_LOOP, 0);
            s->loopRc = geni_spi_transfer(&s->spi, pattern, s->rx, sizeof pattern, 0);
            for (unsigned k = 0; k < 16; ++k) s->loopRx[k] = s->rx[k];
            s->loopTxIn = s->spi.last_tx_in;
            s->loopRxIn = s->spi.last_rx_in;
            IODelay(2000);   // is the data merely late?
            {volatile uint8_t *late = s->spi.dma.rx_virt; for (unsigned k = 0; k < 8; ++k) s->loopRxLate[k] = late[k];}
            static const uint32_t regs[16] = {SE_DMA_TX_PTR_L, SE_DMA_TX_PTR_H, SE_DMA_TX_ATTR, SE_DMA_TX_LEN, SE_DMA_RX_PTR_L,
                SE_DMA_RX_PTR_H, SE_DMA_RX_ATTR, SE_DMA_RX_LEN, SE_GENI_DMA_MODE_EN, SE_SPI_LOOPBACK, SE_GSI_EVENT_EN, SE_IRQ_EN,
                SE_DMA_TX_IRQ_STAT, SE_DMA_RX_IRQ_STAT, SE_GENI_STATUS, SE_GENI_M_IRQ_STATUS};
            for (unsigned k = 0; k < 16; ++k) s->reg[k] = ioRd(s->spi.se.ctx, regs[k]);
            geni_spi_setup(&s->spi, 0, 0);
            rows(*s);
        }
        unsigned forced = 4;
        PE_parse_boot_argn("sheng-touch-mode", &forced, sizeof forced);
        static const unsigned order[4] = {0, 3, 1, 2};
        int r = NVT_ERR_CHIP;
        for (unsigned i = 0; i < 4 && r; ++i) {
            unsigned m = forced < 4 ? forced : order[i];
            geni_spi_setup(&s->spi, ((m & 1) ? GENI_SPI_CPHA : 0) | ((m & 2) ? GENI_SPI_CPOL : 0), 0);
            s->chip = {};
            s->chip.bus = &s->bus;
            s->chip.scratch = s->tx;
            s->chip.rxbuf = s->rx;
            r = nvt_identify(&s->chip);
            s->modeId[i][0] = s->chip.id[0]; s->modeId[i][1] = s->chip.id[1]; s->modeId[i][2] = s->chip.id[2];
            s->modeId[i][3] = s->chip.id[3]; s->modeId[i][4] = s->chip.id[4]; s->modeId[i][5] = s->chip.id[5];
            s->modeRc[i] = r;
            s->modeTried = i + 1;
            s->modeUsed = m;
            rows(*s);
            if (forced < 4) break;
        }
        if (r) {fail(7, r); rows(*s); break;}
        IOLog("UKE TCH: identify ok id%02x%02x%02x%02x%02x%02x mode%u\n",
              s->chip.id[0], s->chip.id[1], s->chip.id[2], s->chip.id[3], s->chip.id[4], s->chip.id[5], s->modeUsed);
        native_touch_stage_done = 3;
        rows(*s);
        if (stage < 4) break;
        if (!&native_touch_firmware || !&native_touch_firmware_size || !native_touch_firmware_size) {fail(8, -2); break;}
        mark(*s, 8);
        const uint8_t *firmware = native_touch_firmware;
        uint8_t *firmwareBuffer = nullptr;
#ifdef UKE_TOUCH_FIRMWARE_ZLIB
        if (!&native_touch_firmware_packed_size || !native_touch_firmware_packed_size) {fail(8, -2); break;}
        firmwareBuffer = static_cast<uint8_t *>(IOMalloc(native_touch_firmware_size));
        if (!firmwareBuffer) {fail(8, -12); break;}
        if (!expandTouchFirmware(firmwareBuffer, native_touch_firmware_size, native_touch_firmware_packed_size)) {
            IOFree(firmwareBuffer, native_touch_firmware_size);
            fail(8, NVT_ERR_FW);
            break;
        }
        firmware = firmwareBuffer;
#endif
        struct nvt_fw fw;
        r = nvt_fw_parse(&fw, firmware, native_touch_firmware_size);
        if (r) {
            if (firmwareBuffer) IOFree(firmwareBuffer, native_touch_firmware_size);
            fail(8, r);
            break;
        }
        s->fwParts = fw.count; s->fwCasc = static_cast<unsigned>(fw.cascade_2nd_header);
        s->fwIlm = fw.part[0].size; s->fwDlm = fw.part[1].size; s->fwSize = static_cast<unsigned>(native_touch_firmware_size);
        mark(*s, 9);
        s->chip.reset_retries = 60;   // vendor: 10 polls of 10 ms; longer here to tell "slow" from "never"
        r = nvt_download_firmware(&s->chip, &fw);
        if (firmwareBuffer) IOFree(firmwareBuffer, native_touch_firmware_size);
        if (r) {fail(9, r); rows(*s); break;}
        IOLog("UKE TCH: firmware downloaded crc ok\n");
        mark(*s, 10);
        struct nvt_fw_info info;
        r = nvt_start_scanning(&s->chip, &info);
        s->vals[18] = info.fw_ver;
        s->vals[19] = info.pid;
        s->vals[20] = info.x_num;
        s->vals[21] = info.y_num;
        if (r && r != NVT_ERR_FW) {fail(10, r); rows(*s); break;}
        IOLog("UKE TCH: scanning v%02x pid%04x %ux%u\n", s->vals[18], s->vals[19], s->vals[20], s->vals[21]);
        native_touch_stage_done = 4;
        rows(*s);
        s->core = static_cast<struct nvt_touch_core *>(IOMalloc(sizeof *s->core));
        if (!s->core) {fail(11, -12); break;}
        nvt_touch_reset(s->core);
        mark(*s, 11);
        uint32_t lastCounter = 0xffffffffu;
        unsigned tick = 0, rowTick = 0, hbTick = 0;
        unsigned penRetryRecovered = 0, penRetryFailed = 0;
        uint64_t consoleHeartbeatNs = 0;
        bool consoleHeartbeatPrinted = false;
        s->mn = 0; s->mx = 0;
        // Event driven (upstream sheng int-189): the controller pulses its interrupt line (GPIO 54, rising edge,
        // devicetree novatek,irq-gpio flags 0x2001) for every frame, the TLMM raises its summary interrupt, the
        // handler acknowledges it and wakes this thread, which then reads the frame. Nothing wakes while nobody
        // touches the panel. sheng-touch-poll=1 brings the polled loop back for diagnosis, and it is also the
        // fallback when the interrupt cannot be armed (native_touch_irq_stats[0] then says 2).
        unsigned pollOnly = 0;
        PE_parse_boot_argn("sheng-touch-poll", &pollOnly, sizeof pollOnly);
        unsigned pencil = 0;
        PE_parse_boot_argn("uke-pencil", &pencil, sizeof pencil);
        PenCapture *pen = nullptr;
        // Modes 1 and 3 are timed diagnostics. Mode 4 owns the system pen stream.
        if (pencil == 1 || pencil == 3 || pencil == 4) {
            pen = static_cast<PenCapture *>(IOMallocZero(sizeof(PenCapture)));
            if (pen) {
                int rollback;
                const int status = nvt_set_p81c_scan(&s->chip, 1, &rollback);
                IOLog("UKE PEN scan mode=3 status=%d rollback=%d ns=%llu\n", status, rollback,
                      (unsigned long long)penCaptureTime());
                if (status) {
                    IOFree(pen, sizeof(PenCapture));
                    pen = nullptr;
                } else {
                    __atomic_store_n(&gPenCapture, pen, __ATOMIC_RELEASE);
                    if (pencil == 4) startPenStream();
                }
            } else {
                IOLog("UKE PEN capture allocation failed\n");
            }
        }
        uint32_t seen = __atomic_load_n(&gTouchIrqEvents, __ATOMIC_ACQUIRE);
        const bool irqArmed = !pollOnly && armTouchIrq(*s);
        uint32_t consecutiveStale = 0;
        bool staleDrained = false;
        bool staleRedozed = false;
        bool skipWait = false;
        uint64_t dozeAfter, lastContact = mach_absolute_time(), lastWake = lastContact;
        nanoseconds_to_absolutetime(3000000000ull, &dozeAfter);
        uint64_t penDeadline = 0;
        uint64_t recentPen = 0;
        uint64_t activePollTicks, activeWindowTicks;
        nanoseconds_to_absolutetime(2000000, &activePollTicks);
        nanoseconds_to_absolutetime(200000000, &activeWindowTicks);
        if (pen && pencil != 4) clock_interval_to_deadline(300, kSecondScale, &penDeadline);
        bool dozeAsked = false;
        for (;;) {
            if (pen && penDeadline && mach_absolute_time() >= penDeadline) {
                int rollback;
                const int status = nvt_set_p81c_scan(&s->chip, 0, &rollback);
                IOLog("UKE PEN stop status=%d frames=%u other=%u\n", status,
                      pen->penFrames, pen->otherFrames);
                stopPenStream();
                pen = nullptr;   // the log writer still owns the published samples for this boot
            }
            if (irqArmed && !skipWait) {
                if (pen && penDeadline) assert_wait_deadline((event_t)&gTouchIrqEvents, THREAD_UNINT, penDeadline);
                else assert_wait((event_t)&gTouchIrqEvents, THREAD_UNINT);
                if (__atomic_load_n(&gTouchIrqEvents, __ATOMIC_ACQUIRE) != seen)
                    clear_wait(current_thread(), THREAD_AWAKENED);
                else thread_block(THREAD_CONTINUE_NULL);
                seen = __atomic_load_n(&gTouchIrqEvents, __ATOMIC_ACQUIRE);
            } else if (irqArmed) {
                seen = __atomic_load_n(&gTouchIrqEvents, __ATOMIC_ACQUIRE);
            }
            skipWait = false;
            native_touch_cost[0] = native_touch_cost[0] + 1;
            const uint64_t pollStart = mach_absolute_time();
            for (;;) {   // every frame that is ready now
                native_touch_loop_step = 1;
                const bool high = (rd32(s->tlmmIrq.va, 4) & 1) != 0;
                s->irqHigh = high;
                if (high) ++s->irqSeen;
                uint8_t pk[NVT_THP_PEN_PEEK_LEN];
                native_touch_loop_step = 2;
                const uint64_t peekAt = mach_absolute_time();
                const int peekStatus = pen ? nvt_peek_pen_header(&s->chip, pk) : nvt_peek_frame_header(&s->chip, pk);
                if (peekStatus) {fail(11, NVT_ERR_BUS); break;}
                touchCostAdd(6, peekAt);
                native_touch_cost[1] = native_touch_cost[1] + 1;
                native_touch_loop_step = 3;
                ++s->peeks;
                for (unsigned q = 0; q < 24; ++q) s->thp[q] = pk[q];
                if ((++rowTick & 255) == 0) rows(*s);
                if (!nvt_peek_valid(pk)) {++s->bad; native_touch_cost[3] = native_touch_cost[3] + 1; break;}
                const unsigned counter = nvt_peek_counter(pk), type = nvt_peek_type(pk);
                if (counter == lastCounter) {
                    native_touch_cost[2] = native_touch_cost[2] + 1;
                    if (irqArmed) {
                        if (consecutiveStale < 0xffffffffu) ++consecutiveStale;
                        if (consecutiveStale == 8 && !staleDrained) {
                            staleDrained = true;
                            const uint64_t readAt = mach_absolute_time();
                            if (nvt_read_frame(&s->chip, s->frame) == 0) {
                                touchCostAdd(7, readAt);
                                native_touch_cost[4] = native_touch_cost[4] + 1;
                                ++s->reads;
                            }
                        }
                    }
                    break;
                }
                consecutiveStale = 0;
                staleDrained = false;
                staleRedozed = false;
                const uint32_t previousCounter = lastCounter;
                lastCounter = counter;
                ++s->fresh;
                s->lastType = type;
                native_touch_doze[3] = type;
                const bool finger = type == 2 || type == 4;
                const unsigned payloadType = pen ? pk[56] : 0;
                const bool penPacket = pen && (isPenType(type) || isPenType(payloadType));
                if (!finger && !pen) continue;
                if (!finger && !penPacket && pen->otherFrames == kOtherSamples) break;
                const size_t length = penPacket ? nvt_pen_frame_length(pk) : NVT_THP_FRAME_LEN;
                if (!length) {
                    if (!pen->observedPayloadType[payloadType]) {
                        pen->observedPayloadType[payloadType] = true;
                        IOLog("UKE PEN unsupported frame length counter=%u payload=%u\n", counter, payloadType);
                    }
                    ++s->bad;
                    continue;
                }
                native_touch_loop_step = 4;
                const uint64_t readAt = mach_absolute_time();
                const bool compact = pencil == 4 && payloadType == 29 &&
                                     length == NVT_THP_PEN_FRAME_MAX;
                int readStatus = compact ? nvt_read_pen_sample(&s->chip, s->frame)
                    : penPacket ? nvt_read_pen_frame(&s->chip, s->frame, length)
                                : nvt_read_frame(&s->chip, s->frame);
                if (compact && !readStatus && !nvt_pen_sample_valid(s->frame, NVT_THP_PEN_SAMPLE_LEN)) {
                    if (nvt_frame_header_valid(s->frame) && s->frame[NVT_THP_HEADER_LEN + 56] == 29)
                        capturePenFrame(*pen, s->frame, NVT_THP_PEN_SAMPLE_LEN, penCaptureTime());
                    // A single retry can catch the next complete matrix after
                    // the controller updates SRAM during the first SPI read.
                    readStatus = nvt_read_pen_sample(&s->chip, s->frame);
                    const bool recovered = !readStatus &&
                        nvt_pen_sample_valid(s->frame, NVT_THP_PEN_SAMPLE_LEN);
                    if (recovered) ++penRetryRecovered;
                    else ++penRetryFailed;
                    if ((penRetryRecovered + penRetryFailed) <= 8)
                        IOLog("UKE PEN compact retry recovered=%u failed=%u\n", penRetryRecovered, penRetryFailed);
                    if (!readStatus && !recovered) {
                        ++s->bad;
                        break;
                    }
                }
                if (readStatus) {fail(11, NVT_ERR_BUS); break;}
                touchCostAdd(7, readAt);
                native_touch_cost[4] = native_touch_cost[4] + 1;
                native_touch_loop_step = 5;
                ++s->reads;
                for (unsigned q = 0; q < 24; ++q) s->head[q] = s->frame[q];
                if (!nvt_frame_header_valid(s->frame)) {++s->bad; continue;}   // torn: the chip rewrote it while it was read
                if (pen) {
                    if (compact) {
                        lastCounter = nvt_frame_counter(s->frame);
                        if (lastCounter == previousCounter) break;
                    } else if (memcmp(pk, s->frame + NVT_THP_HEADER_LEN, NVT_THP_PEN_PEEK_LEN)) {
                        ++s->bad;
                        continue;
                    }
                    const uint64_t capturedAt = penCaptureTime();
                    const size_t bytesRead = compact ? NVT_THP_PEN_SAMPLE_LEN : length;
                    capturePenFrame(*pen, s->frame, static_cast<unsigned>(bytesRead), capturedAt);
                    if (penPacket && payloadType == 29) {
                        streamPenFrame(s->frame, static_cast<unsigned>(bytesRead), capturedAt);
                        recentPen = mach_absolute_time();
                    }
                    if (!finger || penPacket) break;
                }
                native_touch_valid = native_touch_valid + 1;
                if (native_touch_valid == 1) IOLog("UKE TCH: first valid frame type%u\n", type);
                const uint64_t processAt = mach_absolute_time();
                int16_t *matrix = s->matrix;
                nvt_frame_matrix(s->frame, matrix);
                int mn = matrix[0], mx = matrix[0];
                for (unsigned q = 1; q < NVT_NODES; ++q) {if (matrix[q] < mn) mn = matrix[q]; if (matrix[q] > mx) mx = matrix[q];}
                s->mn = mn; s->mx = mx;
                struct nvt_contact out[NVT_SLOTS];
                native_touch_loop_step = 6;
                s->core->pen_in_range = pencil == 4 && &native_hid_pen_in_range && native_hid_pen_in_range();
                const int n = nvt_touch_process(s->core, matrix, type, out, NVT_SLOTS);
                native_touch_loop_step = 7;
                native_touch_frames = native_touch_frames + 1;
                if (n >= 0) {
                    native_touch_contacts = static_cast<uint32_t>(n);
                    if (n > 0) {
                        lastContact = mach_absolute_time();
                        dozeAsked = false;
                        native_touch_last_x = out[0].x;
                        native_touch_last_y = out[0].y;
                    }
                    publish(static_cast<unsigned>(n), out);
                }
                touchCostAdd(8, processAt);
                native_touch_cost[5] = native_touch_cost[5] + 1;
                if ((++tick & 15) == 0) rows(*s);
                if (irqArmed && __atomic_load_n(&gTouchIrqEvents, __ATOMIC_ACQUIRE) == seen) break;
            }
            if (!irqArmed || consecutiveStale == 0) {
                const uint64_t now = mach_absolute_time();
                // A wake after a quiet interval starts a fresh doze window, even if its frame has no contact yet.
                if (now - lastWake >= dozeAfter) {lastContact = now; dozeAsked = false;}
                lastWake = now;
                if (dozeAsked) {
                    native_touch_doze[2] = native_touch_doze[2] + 1;
                } else if (!pen && now - lastContact >= dozeAfter) {
                    dozeAsked = true;
                    native_touch_doze[0] = native_touch_doze[0] + 1;
                    native_touch_doze[2] = 0;
                    if (nvt_set_custom_cmd(&s->chip, 0x01, 0x02)) native_touch_doze[1] = native_touch_doze[1] + 1;
                }
            } else if (consecutiveStale >= 16) {
                // Bound a stuck high-rate GPIO INT storm with unchanged frame counter: mask IRQ across
                // one idle doze re-arm and a 16->32 ms backoff sleep so CPU/IRQ load stays minimal while
                // real touch still wakes within <= 32 ms.
                setTouchIrqEnabled(false);
                const uint64_t now = mach_absolute_time();
                if (!pen && !staleRedozed && now - lastContact >= dozeAfter) {
                    staleRedozed = true;
                    dozeAsked = true;
                    native_touch_doze[0] = native_touch_doze[0] + 1;
                    native_touch_doze[2] = 0;
                    if (nvt_set_custom_cmd(&s->chip, 0x01, 0x02)) native_touch_doze[1] = native_touch_doze[1] + 1;
                }
                IOSleep(consecutiveStale >= 32 ? 32 : 16);
                seen = __atomic_load_n(&gTouchIrqEvents, __ATOMIC_ACQUIRE);
                setTouchIrqEnabled(true);
                uint8_t wakePk[NVT_THP_PEN_PEEK_LEN];
                const int wakePeek = pen ? nvt_peek_pen_header(&s->chip, wakePk)
                                         : nvt_peek_frame_header(&s->chip, wakePk);
                if (wakePeek == 0 && nvt_peek_valid(wakePk) && nvt_peek_counter(wakePk) != lastCounter)
                    skipWait = true;
            }
            if (!irqArmed) {
                const uint64_t now = mach_absolute_time();
                if (pencil == 4 && recentPen && now - recentPen < activeWindowTicks) {
                    // Budget the active poll from its start, including SPI
                    // time. Sleeping after transfer adds an entire period.
                    const uint64_t deadline = pollStart + activePollTicks;
                    if (mach_absolute_time() < deadline) {
                        assert_wait_deadline((event_t)&gTouchIrqEvents, THREAD_UNINT, deadline);
                        thread_block(THREAD_CONTINUE_NULL);
                    }
                } else {
                    IOSleep(pollOnly ? 2 : 10);
                }
            }
            if ((++hbTick & 127) == 0) {   // heartbeat ~1.3 s in poll mode: driver, report and edge counters with the finger set
                char hb[144];
                snprintf(hb, sizeof hb, "f%u ok%u c%u hid%u %d,%d drv%u rpt%u r%d edge%u %u/%u irq%u",
                    native_touch_frames, native_touch_valid, native_touch_contacts, native_touch_hid_reports,
                    native_touch_last_x, native_touch_last_y, native_hid_input_results[3], native_hid_input_events[6],
                    (int)native_hid_input_results[6], native_touch_edge_stats[0], native_touch_edge_stats[1],
                    native_touch_edge_stats[2], native_touch_irq_stats[1]);
                native_progress_touch_line(hb);
                uint64_t nowNs;
                absolutetime_to_nanoseconds(mach_absolute_time(), &nowNs);
                const bool firstHeartbeat = !consoleHeartbeatPrinted;
                // Keep sampling and the diagnostic state fresh; limit only screen log traffic.
                if (firstHeartbeat || nowNs - consoleHeartbeatNs >= UINT64_C(10000000000)) {
                    consoleHeartbeatNs = nowNs;
                    consoleHeartbeatPrinted = true;
                    IOLog("UKE TCH: hb %s\n", hb);
                }
                if (firstHeartbeat)   // once: the HID gate state (HidInputProbe)
                    IOLog("UKE TCH: hid stage%u load%d match%d classes %u %u %u %u %u res%u meta%d obj%llx e%u,%u,%u,%u,%u,%u,%u,%u\n",
                        native_hid_stage, native_hid_load_status, native_hid_matching_load_status,
                        native_hid_class_sizes[0], native_hid_class_sizes[1], native_hid_class_sizes[2],
                        native_hid_class_sizes[3], native_hid_class_sizes[4], native_hid_resource_found,
                        native_hid_input_meta_status, (unsigned long long)native_hid_input_object,
                        native_hid_input_events[0], native_hid_input_events[1], native_hid_input_events[2],
                        native_hid_input_events[3], native_hid_input_events[4], native_hid_input_events[5],
                        native_hid_input_events[6], native_hid_input_events[7]);
            }
        }
    } while (0);
    rows(*s);
}

extern "C" size_t uke_pen_frame_take(UkePenFrame *record) {
    auto *stream = __atomic_load_n(&gPenStream, __ATOMIC_ACQUIRE);
    if (!stream) return 0;
    IOLockLock(stream->lock);
    if (stream->active && !stream->count) {
        uint64_t deadline;
        clock_interval_to_deadline(2, kMillisecondScale, &deadline);
        IOLockSleepDeadline(stream->lock, &stream->count, deadline, THREAD_INTERRUPTIBLE);
    }
    size_t length = 0;
    if (stream->active && stream->count) {
        const auto &source = stream->records[stream->head];
        length = offsetof(UkePenFrame, bytes) + source.length;
        memcpy(record, &source, length);
        stream->dequeuedSequence = source.sequence;
        stream->dequeuedNs = source.continuous_ns;
        stream->head = (stream->head + 1) % PenStream::capacity;
        --stream->count;
    }
    IOLockUnlock(stream->lock);
    return length;
}

extern "C" int uke_pen_hover_submit(const UkePenHoverReport *report) {
    auto *stream = __atomic_load_n(&gPenStream, __ATOMIC_ACQUIRE);
    if (!stream || !&native_hid_pen_hover) return ENODEV;
    const bool tipDown = report->tip_state == UKE_PEN_TIP_CONTACT ||
        (report->tip_state == UKE_PEN_TIP_FROM_PRESSURE && report->pressure);
    if (report->in_range > 1 || report->x > 32767 || report->y > 32767 ||
        report->pressure > 16383 || report->tip_state > UKE_PEN_TIP_CONTACT ||
        (!report->in_range && tipDown) || (!tipDown && report->pressure) ||
        report->tilt_x < -60 || report->tilt_x > 60 || report->tilt_y < -60 || report->tilt_y > 60) return EINVAL;
    uint64_t sampleTicks = 0;
    if (report->in_range) {
        IOLockLock(stream->lock);
        const uint64_t now = penCaptureTime();
        const bool active = stream->active && report->generation == 1 && report->sequence &&
            report->sequence == stream->dequeuedSequence && stream->dequeuedNs <= now &&
            now - stream->dequeuedNs < 100000000;
        if (active && report->sequence != stream->submittedSequence) {
            uint64_t ticks;
            nanoseconds_to_absolutetime(stream->dequeuedNs, &ticks);
            sampleTicks = continuoustime_to_absolutetime(ticks);
            stream->submittedSequence = report->sequence;
        }
        IOLockUnlock(stream->lock);
        if (!active) return ESTALE;
    }
    return native_hid_pen_hover(report->x, report->y, report->in_range, tipDown, report->pressure,
                                report->tilt_x, report->tilt_y, sampleTicks) ? EIO : 0;
}

extern "C" void uke_pencil_log_capture(void) {
    static unsigned index, offset;
    const auto *capture = __atomic_load_n(&gPenCapture, __ATOMIC_ACQUIRE);
    if (!capture) return;
    const unsigned count = __atomic_load_n(&capture->count, __ATOMIC_ACQUIRE);
    // Drain outside the SPI thread, at most 24 short lines per log tick.
    for (unsigned lines = 0; lines < 24 && index < count; ++lines) {
        const auto &sample = capture->samples[index];
        if (offset == 0) {
            IOLog("UKE PEN FRAME %u %u %u %u %llu %u\n", index, sample.counter,
                  nvt_frame_type(sample.bytes), sample.bytes[NVT_THP_HEADER_LEN + 56],
                  (unsigned long long)sample.ns, sample.length);
        }
        static const char digits[] = "0123456789abcdef";
        char hex[2 * 64 + 1];
        const unsigned remaining = sample.length - offset;
        const unsigned bytes = remaining < 64 ? remaining : 64;
        for (unsigned i = 0; i < bytes; ++i) {
            const uint8_t value = sample.bytes[offset + i];
            hex[i * 2] = digits[value >> 4];
            hex[i * 2 + 1] = digits[value & 15];
        }
        hex[bytes * 2] = '\0';
        IOLog("UKE PEN RAW %u %u %s\n", index, offset, hex);
        offset += bytes;
        if (offset == sample.length) {
            ++index;
            offset = 0;
        }
    }
}

extern "C" void native_touch_probe(void) {
    unsigned stage = 0;
    if (!PE_parse_boot_argn("sheng-touch", &stage, sizeof stage) || stage < 1 || native_touch_stage_req) return;
    if (stage > 4) stage = 4;
    native_touch_stage_req = stage;
    thread_t thread = nullptr;
    if (kernel_thread_start(touchThread, nullptr, &thread) == KERN_SUCCESS) thread_deallocate(thread);
    else native_touch_error = -12;
}
