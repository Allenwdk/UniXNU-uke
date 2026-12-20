#if defined(XNU_TARGET_OS_OSX) && XNU_TARGET_OS_OSX
// SPDX-License-Identifier: BSD-2-Clause-Patent
// iPadOS SmartCoverServiceFilter matches Keyboard, Touch Pad and Finger usage
// pairs on a single HID service. The contacts are Physical collections so
// they are included in DeviceUsagePairs. X/Y use centimetres for
// SurfaceDimensions. Keyboard Power controls the on-screen keyboard when
// the cover is folded away.
#include <IOKit/hid/IOHIDDevice.h>
#include "Wn8030.h"
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOWorkLoop.h>
#include <IOKit/IOCommandGate.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/c++/OSString.h>
#include <libkern/c++/OSArray.h>
#include <libkern/c++/OSDictionary.h>
#include <libkern/c++/OSData.h>
#include <pexpert/pexpert.h>
#include <kern/clock.h>

namespace {
constexpr uint8_t kPowerId = 0x07;
constexpr uint8_t kMicMuteId = 0x08;
constexpr uint8_t kPointerId = 0x1a;
constexpr uint8_t kBacklightId = 0x1b;
constexpr uint8_t kLidReportId = 0x1c;
constexpr uint32_t kSmartCoverUsagePage = 0xff09, kSmartCoverLidUsage = 2;
constexpr uint8_t kCapsLockMask = 1u << 1;
// Match UniXNU-sheng macOS non-Apple VID/PID so stock AppleTopCase/AppleHIDKeyboard
// personalities do not hijack the cover and drop reports.
constexpr uint32_t kCoverVendor = 0x15d9, kCoverProduct = 0x00a3;
constexpr uint32_t kLongestReport = WN8030_TOUCHPAD_REPORT;
constexpr uint32_t kPointerReportSize = 8;
constexpr uint32_t kBacklightReportSize = 5;

static inline uint64_t coverNowMs() {
    uint64_t ns = 0;
    absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
    return ns / 1000000ULL;
}

static inline int8_t clampInt8(int32_t v) {
    if (v > 127) return 127;
    if (v < -127) return -127;
    return static_cast<int8_t>(v);
}

// 24A446 BackBoard discovers HES via Apple Vendor / Smart Cover
// (ff00/29) and reads Keyboard events from ff09. Usage 2 is its
// single-sensor open trigger. Down means the magnet is engaged.
constexpr uint8_t kLidDescriptor[] = {
    0x06, 0x00, 0xff, 0x09, 0x29, 0xa1, 0x01, 0x85, kLidReportId,
    0x06, kSmartCoverUsagePage & 0xff, kSmartCoverUsagePage >> 8, 0x09, kSmartCoverLidUsage,
    0x15, 0x00, 0x25, 0x01, 0x75, 0x01, 0x95, 0x01, 0x81, 0x02,
    0x75, 0x07, 0x81, 0x03, 0xc0,
};

#define FINGER \
    0x05, 0x0d, 0x09, 0x22, 0xa1, 0x00, \
    0x09, 0x42, 0x09, 0x32, 0x09, 0x47, 0x15, 0x00, 0x25, 0x01, 0x75, 0x01, 0x95, 0x03, 0x81, 0x02, \
    0x95, 0x05, 0x81, 0x03, \
    0x09, 0x51, 0x26, 0xff, 0x00, 0x75, 0x08, 0x95, 0x01, 0x81, 0x02, \
    0x05, 0x01, 0x65, 0x11, 0x55, 0x0f, 0x75, 0x10, \
    0x09, 0x30, 0x26, WN8030_TOUCHPAD_X_MAX & 0xff, WN8030_TOUCHPAD_X_MAX >> 8, 0x45, WN8030_TOUCHPAD_X_MM, 0x81, 0x02, \
    0x09, 0x31, 0x26, WN8030_TOUCHPAD_Y_MAX & 0xff, WN8030_TOUCHPAD_Y_MAX >> 8, 0x45, WN8030_TOUCHPAD_Y_MM, 0x81, 0x02, \
    0x65, 0x00, 0x55, 0x00, 0x45, 0x00, \
    0xc0,
const uint8_t kDescriptor[] = {
    // Keyboard: 8 modifiers, a reserved byte, 6 keys (usages 0 to 0xa4); Caps Lock LED output.
    // Note: Keyboard Power (0x07 / usage 0x66) is intentionally omitted on macOS because
    // macOS treats it as a held power button, dimming the display and blocking key input.
    0x05, 0x01, 0x09, 0x06, 0xa1, 0x01, 0x85, 0x05,
    0x05, 0x07, 0x19, 0xe0, 0x29, 0xe7, 0x15, 0x00, 0x25, 0x01, 0x75, 0x01, 0x95, 0x08, 0x81, 0x02,
    0x95, 0x01, 0x75, 0x08, 0x81, 0x03,
    0x95, 0x01, 0x75, 0x01, 0x91, 0x03,
    0x05, 0x08, 0x09, 0x02, 0x91, 0x02,
    0x75, 0x06, 0x91, 0x03,
    0x05, 0x07, 0x19, 0x00, 0x2a, 0xa4, 0x00, 0x15, 0x00, 0x26, 0xa4, 0x00, 0x95, 0x06, 0x75, 0x08, 0x81, 0x00,
    // System Microphone Mute LED.
    0x05, 0x08, 0x85, kMicMuteId, 0x09, 0x57, 0x75, 0x01, 0x91, 0x02, 0x75, 0x07, 0x91, 0x03,
    0xc0,
    // Consumer keys: one 16-bit usage, 0 to 0x380.
    0x05, 0x0c, 0x09, 0x01, 0xa1, 0x01, 0x85, 0x06,
    0x19, 0x00, 0x2a, 0x80, 0x03, 0x15, 0x00, 0x26, 0x80, 0x03, 0x75, 0x10, 0x95, 0x01, 0x81, 0x00,
    0xc0,
    // Pointer (UniXNU-sheng macOS layout): 2 buttons, 16-bit signed relative X/Y at 828 cpi,
    // 8-bit vertical wheel and 8-bit horizontal AC Pan (8 bytes total, report ID 0x1a).
    0x05, 0x01, 0x09, 0x02, 0xa1, 0x01, 0x85, kPointerId, 0x09, 0x01, 0xa1, 0x00,
    0x05, 0x09, 0x19, 0x01, 0x29, 0x02, 0x15, 0x00, 0x25, 0x01, 0x75, 0x01, 0x95, 0x02, 0x81, 0x02,
    0x95, 0x06, 0x81, 0x03,
    0xa4, 0x65, 0x13, 0x55, 0x0d, 0x37, 0x6b, 0x65, 0xff, 0xff, 0x47, 0x95, 0x9a, 0x00, 0x00,
    0x05, 0x01, 0x09, 0x30, 0x09, 0x31, 0x16, 0x01, 0x80, 0x26, 0xff, 0x7f, 0x75, 0x10, 0x95, 0x02, 0x81, 0x06, 0xb4,
    0x05, 0x01, 0x09, 0x38, 0x15, 0x81, 0x25, 0x7f, 0x75, 0x08, 0x95, 0x01, 0x81, 0x06,
    0x05, 0x0c, 0x0a, 0x38, 0x02, 0x81, 0x06,
    0xc0, 0xc0,
};
#undef FINGER

struct OutputSink {
    void (*callback)(void *, uint8_t);
    void *context;

    void set(void (*handler)(void *, uint8_t), void *ctx) {
        context = ctx;
        __atomic_store_n(&callback, handler, __ATOMIC_RELEASE);
    }

    void operator()(uint8_t value) const {
        auto handler = __atomic_load_n(&callback, __ATOMIC_ACQUIRE);
        if (handler)
            handler(context, value);
    }
};
OutputSink capsLockSink{}, micMuteSink{}, backlightSink{};

bool validInputLength(const uint8_t *bytes, uint32_t length) {
    switch (bytes[0]) {
    case WN8030_KEYBOARD_ID: return length == WN8030_KEYBOARD_REPORT;
    case WN8030_CONSUMER_ID: return length == WN8030_CONSUMER_REPORT;
    case kPowerId: return length == 2;
    case WN8030_TOUCHPAD_ID: return length == WN8030_TOUCHPAD_REPORT;
    default: return false;
    }
}
}  // namespace

// [0] devices started, [1] input reports, [2] failed input reports, [3] output reports, [4] feature reads, [5] last failure
extern "C" {volatile int32_t native_keyboard_hid_stats[6];}

// Native Apple Magic Trackpad 2 HID simulator matching AppleTopCaseHIDEventDriver
// ("Trackpad HID Bridge - MT", VID=0x05ac PID=0x0002 -> AppleMultitouchTrackpadHIDEventDriver).
// Protocol reference: acidanthera/VoodooInput (BSD-3-Clause).
namespace {
constexpr uint32_t kMt2VendorApple = 0x05ac;
constexpr uint32_t kMt2ProductBridge = 0x0002;
constexpr int32_t  kMt2MaxX = 7100;   // [-3550, +3550] strictly inside 0xD9 [-73.56, +78.69] mm
constexpr int32_t  kMt2MaxY = 4700;   // [-2350, +2350] strictly inside 0xD9 [-1.74, +99.56] mm
// Report full Magic Trackpad 2 physical dimensions (156.0mm x 110.4mm in 0.01 mm units)
// so AppleMultitouchDriver's mm-based thresholds for 3-finger Mission Control, Space swipe,
// 2-finger pinch, and momentum scroll work effortlessly on the compact 94x42mm Pad 7 pad.
constexpr uint32_t kMt2PhysW = 15600u;  // 0x3cf0 = 156.00 mm
constexpr uint32_t kMt2PhysH = 11040u;  // 0x2b20 = 110.40 mm
constexpr uint8_t  kMt2StateStart    = 0x3;  // NEAR | TRANSITION
constexpr uint8_t  kMt2StateActive   = 0x4;  // CONTACT
constexpr uint8_t  kMt2StateStop     = 0x7;  // CONTACT | NEAR | TRANSITION
constexpr unsigned kMt2HeaderBytes   = 12;
constexpr unsigned kMt2FingerBytes   = 9;
constexpr unsigned kMt2MaxFingers    = 8;
constexpr unsigned kMt2MaxReportBytes = kMt2HeaderBytes + kMt2FingerBytes * kMt2MaxFingers;

constexpr uint8_t kMt2ReportDescriptor[] = {
    0x05, 0x01, 0x09, 0x02, 0xa1, 0x01, 0x09, 0x01, 0xa1, 0x00,
    0x05, 0x09, 0x19, 0x01, 0x29, 0x03, 0x15, 0x00, 0x25, 0x01,
    0x85, 0x02, 0x95, 0x03, 0x75, 0x01, 0x81, 0x02, 0x95, 0x01,
    0x75, 0x05, 0x81, 0x01, 0x05, 0x01, 0x09, 0x30, 0x09, 0x31,
    0x15, 0x81, 0x25, 0x7f, 0x75, 0x08, 0x95, 0x02, 0x81, 0x06,
    0x95, 0x04, 0x75, 0x08, 0x81, 0x01, 0xc0, 0xc0,
    0x05, 0x0d, 0x09, 0x05, 0xa1, 0x01, 0x06, 0x00, 0xff, 0x09,
    0x0c, 0x15, 0x00, 0x26, 0xff, 0x00, 0x75, 0x08, 0x95, 0x10,
    0x85, 0x3f, 0x81, 0x22, 0xc0,
    0x06, 0x00, 0xff, 0x09, 0x0c, 0xa1, 0x01, 0x06, 0x00, 0xff,
    0x09, 0x0c, 0x15, 0x00, 0x26, 0xff, 0x00, 0x85, 0x44, 0x75,
    0x08, 0x96, 0x6b, 0x05, 0x81, 0x00, 0xc0,
};

static inline void packMt2Timestamp(uint8_t ts[3], uint64_t ms) {
    ts[0] = static_cast<uint8_t>(((ms << 3) & 0xffu) | 0x4u);
    ts[1] = static_cast<uint8_t>((ms >> 5) & 0xffu);
    ts[2] = static_cast<uint8_t>((ms >> 13) & 0xffu);
}

static inline void packMt2Finger(uint8_t out[kMt2FingerBytes],
                                 int16_t x, int16_t y,
                                 uint8_t fingerType, uint8_t state,
                                 uint8_t major, uint8_t minor, uint8_t size, uint8_t pressure,
                                 uint8_t identifier) {
    const uint32_t word0 =
        (static_cast<uint32_t>(static_cast<int32_t>(x)) & 0x1fffu) |
        ((static_cast<uint32_t>(static_cast<int32_t>(y)) & 0x1fffu) << 13) |
        ((static_cast<uint32_t>(fingerType) & 0x7u) << 26) |
        ((static_cast<uint32_t>(state) & 0x7u) << 29);
    out[0] = static_cast<uint8_t>(word0 & 0xffu);
    out[1] = static_cast<uint8_t>((word0 >> 8) & 0xffu);
    out[2] = static_cast<uint8_t>((word0 >> 16) & 0xffu);
    out[3] = static_cast<uint8_t>((word0 >> 24) & 0xffu);
    out[4] = major;
    out[5] = minor;
    out[6] = size;
    out[7] = pressure;
    out[8] = static_cast<uint8_t>((0x4u << 5) | (identifier & 0x0fu));  // angle=pi/2, touchID
}
}  // namespace

class UkeMagicTrackpad : public IOHIDDevice {
    OSDeclareDefaultStructors(UkeMagicTrackpad)
    IOWorkLoop *loop = nullptr;
    IOCommandGate *gate = nullptr;
    IOBufferMemoryDescriptor *reportBuf = nullptr;
    OSData *pendingGetReport = nullptr;
    uint64_t startMs = 0;
    uint64_t lastTsMs = 0;
    bool gateAdded = false;
    bool ready = false;
    bool stopping = false;

    struct TrackedContact {
        bool active = false;
        int16_t x = 0;
        int16_t y = 0;
        uint8_t fingerType = 2;
    };
    TrackedContact slots[15]{};
    bool anyWasActive = false;
    bool threeAnchorValid = false;
    int32_t threeAnchorX = 0;
    int32_t threeAnchorY = 0;
    int32_t threeAddX = 0;
    int32_t threeAddY = 0;

    IOReturn dispatchBytes(const uint8_t *bytes, uint32_t len) {
        if (!reportBuf || len > kMt2MaxReportBytes) return kIOReturnBadArgument;
        reportBuf->setLength(len);
        if (reportBuf->writeBytes(0, bytes, len) != len) return kIOReturnNoSpace;
        const IOReturn r = handleReport(reportBuf, kIOHIDReportTypeInput, 0);
        if (r == kIOReturnSuccess)
            __atomic_add_fetch(&native_keyboard_hid_stats[1], 1, __ATOMIC_RELAXED);
        return r;
    }

    static IOReturn submitGated(OSObject *owner, void *framePtr, void *surfacePtr, void *, void *) {
        auto *self = OSDynamicCast(UkeMagicTrackpad, owner);
        if (!self || self->stopping || !self->ready) return kIOReturnNotReady;
        const auto *in = static_cast<const uint8_t *>(framePtr);
        const bool surfaceOn = reinterpret_cast<uintptr_t>(surfacePtr) != 0;
        return self->processFrame(in, surfaceOn);
    }

    IOReturn processFrame(const uint8_t in[WN8030_TOUCHPAD_REPORT], bool surfaceOn) {
        const uint8_t button = (in[1] & 0x03u) ? 1u : 0u;
        bool curActive[15]{};
        int16_t curX[15]{};
        int16_t curY[15]{};
        unsigned activeCount = 0;

        if (surfaceOn) {
            for (unsigned i = 0; i < WN8030_TOUCHPAD_FINGERS; ++i) {
                const uint8_t *c = in + 2 + 6 * i;
                if (!(c[0] & 1u)) continue;
                const uint8_t id = static_cast<uint8_t>(c[1] % 15u);
                const int32_t rawX = static_cast<int32_t>(c[2] | (static_cast<uint32_t>(c[3]) << 8));
                const int32_t rawY = static_cast<int32_t>(c[4] | (static_cast<uint32_t>(c[5]) << 8));
                // Undo sheng Y flip: uke raw Y already increases top-to-bottom.
                const int32_t ux = rawX;
                const int32_t uy = static_cast<int32_t>(WN8030_TOUCHPAD_Y_MAX) - rawY;
                const int32_t scaledX = (ux * kMt2MaxX) / static_cast<int32_t>(WN8030_TOUCHPAD_X_MAX);
                const int32_t scaledY = (uy * kMt2MaxY) / static_cast<int32_t>(WN8030_TOUCHPAD_Y_MAX);
                curActive[id] = true;
                curX[id] = static_cast<int16_t>(scaledX - (kMt2MaxX / 2));
                curY[id] = static_cast<int16_t>((kMt2MaxY / 2) - scaledY);
                ++activeCount;
            }
        }

        const bool inputActive = (activeCount > 0) || (button != 0);
        if (!inputActive && !anyWasActive) {
            threeAnchorValid = false;
            threeAddX = threeAddY = 0;
            return kIOReturnSuccess;
        }

        // On the compact 94x42mm Pad 7 trackpad, 3 side-by-side fingers only have ~45-55%
        // of the pad width/height to travel. Apply a smooth 1.8x centroid displacement gain
        // during 3-finger gestures (preserving exact inter-finger spacing), AND keep the
        // frozen offset active while fingers lift (3 -> 2 -> 1 -> 0) so the remaining
        // fingers never teleport backward right before release (which causes snap-back!).
        if (activeCount >= 3) {
            int32_t sumX = 0, sumY = 0;
            for (unsigned id = 0; id < 15; ++id) {
                if (curActive[id]) { sumX += curX[id]; sumY += curY[id]; }
            }
            const int32_t cx = sumX / static_cast<int32_t>(activeCount);
            const int32_t cy = sumY / static_cast<int32_t>(activeCount);
            if (!threeAnchorValid) {
                threeAnchorValid = true;
                threeAnchorX = cx;
                threeAnchorY = cy;
                threeAddX = 0;
                threeAddY = 0;
            } else {
                threeAddX = ((cx - threeAnchorX) * 5) / 10;
                threeAddY = ((cy - threeAnchorY) * 5) / 10;
            }
        }
        if (threeAnchorValid && activeCount > 0) {
            for (unsigned id = 0; id < 15; ++id) {
                if (!curActive[id]) continue;
                int32_t nx = static_cast<int32_t>(curX[id]) + threeAddX;
                int32_t ny = static_cast<int32_t>(curY[id]) + threeAddY;
                if (nx > (kMt2MaxX / 2)) nx = (kMt2MaxX / 2);
                if (nx < -(kMt2MaxX / 2)) nx = -(kMt2MaxX / 2);
                if (ny > (kMt2MaxY / 2)) ny = (kMt2MaxY / 2);
                if (ny < -(kMt2MaxY / 2)) ny = -(kMt2MaxY / 2);
                curX[id] = static_cast<int16_t>(nx);
                curY[id] = static_cast<int16_t>(ny);
            }
        }
        if (activeCount == 0) {
            threeAnchorValid = false;
            threeAddX = threeAddY = 0;
        }

        uint8_t rep[kMt2MaxReportBytes]{};
        // Enforce strictly monotonic 8ms (125 Hz) timestamps so I2C FIFO bursts never
        // produce dt=0ms (zero velocity) or dt=1ms (+22 reverse velocity spikes!).
        const uint64_t nowRelMs = coverNowMs() - startMs;
        if (!anyWasActive) {
            lastTsMs = (nowRelMs > lastTsMs + 8u) ? nowRelMs : (lastTsMs + 8u);
        } else {
            lastTsMs += 8u;
        }
        uint64_t relMs = lastTsMs;
        rep[0] = 0x02u;  // ReportID
        rep[1] = button;
        rep[7] = inputActive ? 0x03u : 0x02u;  // TouchActive
        rep[8] = 0x31u;  // multitouch_report_id
        packMt2Timestamp(rep + 9, relMs);

        uint8_t usedFingerMask = 0;
        for (unsigned id = 0; id < 15; ++id) {
            if (slots[id].active && curActive[id] && slots[id].fingerType < 8)
                usedFingerMask |= static_cast<uint8_t>(1u << slots[id].fingerType);
        }
        auto allocFingerType = [&usedFingerMask]() -> uint8_t {
            static constexpr uint8_t kOrder[] = {2u, 3u, 4u, 5u, 1u};  // Index, Middle, Ring, Little, Thumb
            for (uint8_t ft : kOrder) {
                if (!(usedFingerMask & static_cast<uint8_t>(1u << ft))) {
                    usedFingerMask |= static_cast<uint8_t>(1u << ft);
                    return ft;
                }
            }
            return 2u;
        };

        unsigned outCount = 0;
        for (unsigned id = 0; id < 15 && outCount < kMt2MaxFingers; ++id) {
            if (curActive[id]) {
                const bool wasActive = slots[id].active;
                const uint8_t ftype = wasActive ? slots[id].fingerType : allocFingerType();
                const uint8_t state = wasActive ? kMt2StateActive : kMt2StateStart;
                const uint8_t major = button ? 40u : 20u;
                const uint8_t minor = button ? 40u : 20u;
                const uint8_t size  = button ? 20u : 10u;
                const uint8_t pressure = button ? 160u : 5u;
                packMt2Finger(rep + kMt2HeaderBytes + outCount * kMt2FingerBytes,
                              curX[id], curY[id], ftype, state, major, minor, size, pressure,
                              static_cast<uint8_t>(id + 1u));
                slots[id].active = true;
                slots[id].x = curX[id];
                slots[id].y = curY[id];
                slots[id].fingerType = ftype;
                ++outCount;
            } else if (slots[id].active) {
                packMt2Finger(rep + kMt2HeaderBytes + outCount * kMt2FingerBytes,
                              slots[id].x, slots[id].y, slots[id].fingerType, kMt2StateStop,
                              0u, 0u, 0u, 0u, static_cast<uint8_t>(id + 1u));
                slots[id].active = false;
                ++outCount;
            }
        }

        const uint32_t totalLen = kMt2HeaderBytes + outCount * kMt2FingerBytes;
        IOReturn r = dispatchBytes(rep, totalLen);

        if (!inputActive) {
            anyWasActive = false;
            // Magic Trackpad 2 lift-off teardown sequence at 8ms cadence.
            lastTsMs += 8u;
            packMt2Timestamp(rep + 9, lastTsMs);
            if (outCount > 0) {
                for (unsigned k = 0; k < outCount; ++k) {
                    uint8_t *fp = rep + kMt2HeaderBytes + k * kMt2FingerBytes;
                    fp[4] = 0; fp[5] = 0; fp[6] = 0; fp[7] = 0;
                }
                dispatchBytes(rep, totalLen);
                for (unsigned k = 0; k < outCount; ++k) {
                    uint8_t *fp = rep + kMt2HeaderBytes + k * kMt2FingerBytes;
                    // Clear fingerType and State (bits 26..31 of word0 -> upper 6 bits of byte 3)
                    fp[3] &= 0x03u;
                }
                dispatchBytes(rep, totalLen);
            }
            lastTsMs += 8u;
            packMt2Timestamp(rep + 9, lastTsMs);
            dispatchBytes(rep, kMt2HeaderBytes);
        } else {
            anyWasActive = true;
        }
        return r;
    }

public:
    using IOHIDDevice::getReport;
    using IOHIDDevice::setReport;
    bool isReady() const {return ready && !stopping;}

    void submitTouchpadFrame(const uint8_t in[WN8030_TOUCHPAD_REPORT], bool surfaceOn) {
        if (!gate || !ready || stopping) return;
        uint8_t copy[WN8030_TOUCHPAD_REPORT];
        memcpy(copy, in, sizeof copy);
        gate->runAction(&UkeMagicTrackpad::submitGated, copy,
                        reinterpret_cast<void *>(static_cast<uintptr_t>(surfaceOn ? 1u : 0u)));
    }

    IOWorkLoop *getWorkLoop() const override {return loop;}
    OSString *newManufacturerString() const override {return OSString::withCString("Apple Inc.");}
    OSString *newProductString() const override {return OSString::withCString("Magic Trackpad 2");}
    OSString *newSerialNumberString() const override {return OSString::withCString("Uke Magic Trackpad 2 Bridge");}
    OSString *newTransportString() const override {return OSString::withCString("I2C");}
    OSNumber *newVendorIDNumber() const override {return OSNumber::withNumber(kMt2VendorApple, 32);}
    OSNumber *newProductIDNumber() const override {return OSNumber::withNumber(kMt2ProductBridge, 32);}
    OSNumber *newVersionNumber() const override {return OSNumber::withNumber(0x804u, 32);}
    OSNumber *newLocationIDNumber() const override {return OSNumber::withNumber(0x14400000u, 32);}
    OSNumber *newPrimaryUsagePageNumber() const override {return OSNumber::withNumber(0x01u, 32);}
    OSNumber *newPrimaryUsageNumber() const override {return OSNumber::withNumber(0x02u, 32);}

    IOReturn newReportDescriptor(IOMemoryDescriptor **out) const override {
        if (!out) return kIOReturnBadArgument;
        *out = IOBufferMemoryDescriptor::withBytes(kMt2ReportDescriptor, sizeof kMt2ReportDescriptor, kIODirectionNone);
        return *out ? kIOReturnSuccess : kIOReturnNoMemory;
    }

    IOReturn setReport(IOMemoryDescriptor *report, IOHIDReportType, IOOptionBits options) override {
        const uint8_t reportId = static_cast<uint8_t>(options & 0xffu);
        if (!report) return kIOReturnBadArgument;
        if (reportId != 0x01u) return kIOReturnSuccess;
        uint8_t raw[64]{};
        const IOByteCount len = report->getLength() < sizeof(raw) ? report->getLength() : sizeof(raw);
        if (len < 2) return kIOReturnSuccess;
        if (report->prepare() == kIOReturnSuccess) {
            report->readBytes(0, raw, len);
            report->complete();
        } else {
            report->readBytes(0, raw, len);
        }
        OSSafeReleaseNULL(pendingGetReport);
        pendingGetReport = OSData::withCapacity(24);
        if (!pendingGetReport) return kIOReturnNoMemory;

        const uint8_t wL = static_cast<uint8_t>(kMt2PhysW & 0xffu);
        const uint8_t wH = static_cast<uint8_t>((kMt2PhysW >> 8) & 0xffu);
        const uint8_t hL = static_cast<uint8_t>(kMt2PhysH & 0xffu);
        const uint8_t hH = static_cast<uint8_t>((kMt2PhysH >> 8) & 0xffu);
        switch (raw[1]) {
        case 0xDB: { const uint8_t b[] = {0x01, 0xDB, 0x00, 0x49, 0x00}; pendingGetReport->appendBytes(b, sizeof b); break; }
        case 0xD1: { const uint8_t b[] = {0x01, 0xD1, 0x00, 0x01, 0x00}; pendingGetReport->appendBytes(b, sizeof b); break; }
        case 0xD3: { const uint8_t b[] = {0x01, 0xD3, 0x00, 0x0C, 0x00}; pendingGetReport->appendBytes(b, sizeof b); break; }
        case 0xD0: { const uint8_t b[] = {0x01, 0xD0, 0x00, 0x0F, 0x00}; pendingGetReport->appendBytes(b, sizeof b); break; }
        case 0xA1: { const uint8_t b[] = {0x01, 0xA1, 0x00, 0x06, 0x00}; pendingGetReport->appendBytes(b, sizeof b); break; }
        case 0xD9: {
            const uint8_t b[] = {0xD9, wL, wH, 0x00, 0x00, hL, hH, 0x00, 0x00,
                                 0x44, 0xE3, 0x52, 0xFF, 0xBD, 0x1E, 0xE4, 0x26};
            pendingGetReport->appendBytes(b, sizeof b);
            break;
        }
        case 0x7F: { const uint8_t b[] = {0x01, 0x7F, 0x00, 0x04, 0x00}; pendingGetReport->appendBytes(b, sizeof b); break; }
        case 0xC8: { const uint8_t b[] = {0x01, 0xC8, 0x00, 0x01, 0x00}; pendingGetReport->appendBytes(b, sizeof b); break; }
        default: break;
        }
        return kIOReturnSuccess;
    }

    IOReturn getReport(IOMemoryDescriptor *report, IOHIDReportType, IOOptionBits options) override {
        const uint8_t reportId = static_cast<uint8_t>(options & 0xffu);
        if (!report) return kIOReturnBadArgument;
        const uint8_t wL = static_cast<uint8_t>(kMt2PhysW & 0xffu);
        const uint8_t wH = static_cast<uint8_t>((kMt2PhysW >> 8) & 0xffu);
        const uint8_t hL = static_cast<uint8_t>(kMt2PhysH & 0xffu);
        const uint8_t hH = static_cast<uint8_t>((kMt2PhysH >> 8) & 0xffu);

        uint8_t out[96]{};
        uint32_t outLen = 0;
        const uint8_t *src = out;

        if (reportId == 0x01u) {
            if (!pendingGetReport) return kIOReturnNoResources;
            src = static_cast<const uint8_t *>(pendingGetReport->getBytesNoCopy());
            outLen = pendingGetReport->getLength();
        } else if (reportId == 0x00u) {
            const uint8_t b[] = {0x00, 0x01};
            memcpy(out, b, sizeof b); outLen = sizeof b;
        } else if (reportId == 0x02u) {
            const uint8_t b[] = {0x02, 0x01};
            memcpy(out, b, sizeof b); outLen = sizeof b;
        } else if (reportId == 0xD1u) {
            const uint8_t b[] = {0xD1, 0x81};
            memcpy(out, b, sizeof b); outLen = sizeof b;
        } else if (reportId == 0xD3u) {
            const uint8_t b[] = {0xD3, 0x01, 0x16, 0x1E, 0x03, 0x95, 0x00, 0x14, 0x1E, 0x62, 0x05, 0x00, 0x00};
            memcpy(out, b, sizeof b); outLen = sizeof b;
        } else if (reportId == 0xD0u) {
            const uint8_t b[] = {0xD0, 0x02, 0x01, 0x00, 0x14, 0x01, 0x00, 0x1E, 0x00, 0x02, 0x14, 0x02, 0x01, 0x0E, 0x02, 0x00};
            memcpy(out, b, sizeof b); outLen = sizeof b;
        } else if (reportId == 0xA1u) {
            const uint8_t b[] = {0xA1, 0x00, 0x00, 0x05, 0x00, 0xFC, 0x01};
            memcpy(out, b, sizeof b); outLen = sizeof b;
        } else if (reportId == 0xD9u) {
            const uint8_t b[] = {0xD9, wL, wH, 0x00, 0x00, hL, hH, 0x00, 0x00,
                                 0x44, 0xE3, 0x52, 0xFF, 0xBD, 0x1E, 0xE4, 0x26};
            memcpy(out, b, sizeof b); outLen = sizeof b;
        } else if (reportId == 0x7Fu) {
            const uint8_t b[] = {0x7F, 0x00, 0x00, 0x00, 0x00};
            memcpy(out, b, sizeof b); outLen = sizeof b;
        } else if (reportId == 0xC8u) {
            const uint8_t b[] = {0xC8, 0x08};
            memcpy(out, b, sizeof b); outLen = sizeof b;
        } else if (reportId == 0xDBu) {
            const uint8_t b[] = {
                0xDB, 0x01, 0x02, 0x00,
                0xD1, 0x81,
                0x0D, 0x00,
                0xD3, 0x01, 0x16, 0x1E, 0x03, 0x95, 0x00, 0x14, 0x1E, 0x62, 0x05, 0x00, 0x00,
                0x10, 0x00,
                0xD0, 0x02, 0x01, 0x00, 0x14, 0x01, 0x00, 0x1E, 0x00, 0x02, 0x14, 0x02, 0x01, 0x0E, 0x02, 0x00,
                0x07, 0x00,
                0xA1, 0x00, 0x00, 0x05, 0x00, 0xFC, 0x01,
                0x11, 0x00,
                0xD9, wL, wH, 0x00, 0x00, hL, hH, 0x00, 0x00, 0x44, 0xE3, 0x52, 0xFF, 0xBD, 0x1E, 0xE4, 0x26,
                0x7F, 0x00, 0x00, 0x00, 0x00
            };
            memcpy(out, b, sizeof b); outLen = sizeof b;
        } else {
            return kIOReturnUnsupported;
        }

        const uint32_t copyLen = outLen < report->getLength() ? outLen : static_cast<uint32_t>(report->getLength());
        if (copyLen) {
            if (report->prepare() == kIOReturnSuccess) {
                report->writeBytes(0, src, copyLen);
                report->complete();
            } else {
                report->writeBytes(0, src, copyLen);
            }
        }
        return kIOReturnSuccess;
    }

    bool start(IOService *provider) override {
        loop = IOWorkLoop::workLoop();
        if (!loop) return false;
        gate = IOCommandGate::commandGate(this);
        if (!gate || loop->addEventSource(gate) != kIOReturnSuccess) return false;
        gateAdded = true;
        reportBuf = IOBufferMemoryDescriptor::withCapacity(kMt2MaxReportBytes, kIODirectionNone);
        if (!reportBuf) return false;
        startMs = coverNowMs();
        if (!IOHIDDevice::start(provider)) return false;
        ready = true;
        IOLog("UKE MT2: started Magic Trackpad 2 HID bridge (VID=0x%04x PID=0x%04x phys=%ux%u)\n",
              kMt2VendorApple, kMt2ProductBridge, kMt2PhysW, kMt2PhysH);
        return true;
    }

    void stop(IOService *provider) override {
        ready = false;
        if (gateAdded) gate->runAction([](OSObject *owner, void *, void *, void *, void *) -> IOReturn {
            static_cast<UkeMagicTrackpad *>(owner)->stopping = true;
            return kIOReturnSuccess;
        });
        IOHIDDevice::stop(provider);
    }

    void free() override {
        if (gateAdded && loop && gate) loop->removeEventSource(gate);
        OSSafeReleaseNULL(pendingGetReport);
        OSSafeReleaseNULL(reportBuf);
        OSSafeReleaseNULL(gate);
        OSSafeReleaseNULL(loop);
        IOHIDDevice::free();
    }
};
OSDefineMetaClassAndStructors(UkeMagicTrackpad, IOHIDDevice)

class ShengKeyboardCover : public IOHIDDevice {
    OSDeclareDefaultStructors(ShengKeyboardCover)
    IOWorkLoop *inputLoop = nullptr;
    IOCommandGate *gate = nullptr;
    uint8_t enabled = 1;
    uint8_t surfaceEnabled = 1;
    uint8_t lidClosed = 0;
    bool lidSensor = false;
    uint32_t backlight = 0;
    IOBufferMemoryDescriptor *inputReport = nullptr;
    UkeMagicTrackpad *mt2 = nullptr;
    bool gateAdded = false, stopping = false, reporting = false;
    // Touchpad -> macOS Mouse gesture translator state (protected by gate).
    struct TouchpadState {
        bool     trackingOne = false;
        uint8_t  oneId = 0;
        int32_t  lastX = 0, lastY = 0;
        int32_t  accX = 0, accY = 0;
        bool     trackingTwo = false;
        int32_t  lastTwoX = 0, lastTwoY = 0;
        int32_t  accScrollX = 0, accScrollY = 0;
        bool     trackingThree = false;
        bool     threeFired = false;
        int32_t  threeStartX = 0, threeStartY = 0;
        uint8_t  prevButtons = 0;
        uint8_t  maxFingers = 0;
        bool     tapCandidate = false;
        bool     physClickSeen = false;
        uint64_t touchStartMs = 0;
        int32_t  tapMoveTotal = 0;
    } tp{};

    IOReturn dispatchPointer(uint8_t buttons, int32_t dx, int32_t dy, int32_t vwheel, int32_t hpan) {
        if (dx > 32767) dx = 32767;
        if (dx < -32767) dx = -32767;
        if (dy > 32767) dy = 32767;
        if (dy < -32767) dy = -32767;
        const int16_t sx = static_cast<int16_t>(dx);
        const int16_t sy = static_cast<int16_t>(dy);
        uint8_t rep[kPointerReportSize] = {
            kPointerId,
            buttons,
            static_cast<uint8_t>(sx & 0xff),
            static_cast<uint8_t>((sx >> 8) & 0xff),
            static_cast<uint8_t>(sy & 0xff),
            static_cast<uint8_t>((sy >> 8) & 0xff),
            static_cast<uint8_t>(clampInt8(vwheel)),
            static_cast<uint8_t>(clampInt8(hpan)),
        };
        return dispatchRawReport(rep, sizeof rep);
    }

    IOReturn emitCtrlArrow(uint8_t arrowUsage) {
        // Synthesize Ctrl + Arrow (Mission Control / App Expose / Switch Space)
        uint8_t down[WN8030_KEYBOARD_REPORT] = {WN8030_KEYBOARD_ID, 0x01, 0, arrowUsage, 0, 0, 0, 0, 0};
        uint8_t up[WN8030_KEYBOARD_REPORT]   = {WN8030_KEYBOARD_ID, 0x00, 0, 0, 0, 0, 0, 0, 0};
        IOReturn r = dispatchRawReport(down, sizeof down);
        if (r == kIOReturnSuccess) r = dispatchRawReport(up, sizeof up);
        return r;
    }

    IOReturn dispatchRawReport(const uint8_t *bytes, uintptr_t count) {
        if (!inputReport || !count || count > kLongestReport) return kIOReturnBadArgument;
        reporting = true;
        inputReport->setLength(count);
        const IOReturn result = inputReport->writeBytes(0, bytes, count) == count
            ? handleReport(inputReport, kIOHIDReportTypeInput, 0) : kIOReturnNoSpace;
        reporting = false;
        if (result) {native_keyboard_hid_stats[2] = native_keyboard_hid_stats[2] + 1; native_keyboard_hid_stats[5] = result;}
        else native_keyboard_hid_stats[1] = native_keyboard_hid_stats[1] + 1;
        return result;
    }

    IOReturn handleTouchpadFrame(const uint8_t in[WN8030_TOUCHPAD_REPORT]) {
        constexpr int32_t kScrollDiv = 36;
        constexpr int32_t kJumpLimit = 600;
        constexpr uint64_t kTapMaxMs = 240;
        constexpr int32_t kTapMaxMove = 90;

        const bool surfaceOn = __atomic_load_n(&surfaceEnabled, __ATOMIC_ACQUIRE) != 0;
        if (mt2 && mt2->isReady()) {
            mt2->submitTouchpadFrame(in, surfaceOn);
            return kIOReturnSuccess;
        }
        const uint8_t rawButtons = in[1] & 0x03u;
        uint8_t activeCount = 0;
        uint8_t ids[WN8030_TOUCHPAD_FINGERS] = {};
        int32_t xs[WN8030_TOUCHPAD_FINGERS] = {};
        int32_t ys[WN8030_TOUCHPAD_FINGERS] = {};

        if (surfaceOn) {
            for (unsigned i = 0; i < WN8030_TOUCHPAD_FINGERS; ++i) {
                const uint8_t *c = in + 2 + 6 * i;
                if (!(c[0] & 1u)) continue;  // tip down
                ids[activeCount] = c[1];
                // wn8030_touchpad_report() flips Y for sheng, whereas Xiaomi Pad 7 (uke)
                // raw Y already increases top-to-bottom; undo the Y flip here while keeping X.
                const int32_t rawX = (int32_t)(c[2] | ((uint32_t)c[3] << 8));
                const int32_t rawY = (int32_t)(c[4] | ((uint32_t)c[5] << 8));
                xs[activeCount] = rawX;
                ys[activeCount] = (int32_t)WN8030_TOUCHPAD_Y_MAX - rawY;
                ++activeCount;
            }
        }

        const uint64_t now = coverNowMs();
        int32_t dx = 0, dy = 0, vwheel = 0, hpan = 0;
        uint8_t outButtons = 0;
        if (rawButtons & 1u) {
            outButtons = (activeCount >= 2) ? 0x02u : 0x01u;
            tp.physClickSeen = true;
            tp.tapCandidate = false;
        } else if (rawButtons & 2u) {
            outButtons = 0x02u;
            tp.physClickSeen = true;
            tp.tapCandidate = false;
        }

        if (activeCount == 0) {
            uint8_t tapButton = 0;
            if (tp.tapCandidate && !tp.physClickSeen && !tp.threeFired &&
                (now - tp.touchStartMs) <= kTapMaxMs && tp.tapMoveTotal <= kTapMaxMove) {
                tapButton = (tp.maxFingers >= 2) ? 0x02u : 0x01u;
            }
            tp.trackingOne = false;
            tp.trackingTwo = false;
            tp.trackingThree = false;
            tp.threeFired = false;
            tp.accX = tp.accY = tp.accScrollX = tp.accScrollY = 0;
            tp.maxFingers = 0;
            tp.tapCandidate = false;
            tp.physClickSeen = false;
            tp.tapMoveTotal = 0;

            if (tapButton) {
                IOReturn r = dispatchPointer(tapButton, 0, 0, 0, 0);
                if (r == kIOReturnSuccess) r = dispatchPointer(0, 0, 0, 0, 0);
                tp.prevButtons = 0;
                return r;
            }
            if (outButtons != tp.prevButtons) {
                tp.prevButtons = outButtons;
                return dispatchPointer(outButtons, 0, 0, 0, 0);
            }
            return kIOReturnSuccess;
        }

        if (tp.maxFingers == 0) {
            tp.touchStartMs = now;
            tp.tapCandidate = !tp.physClickSeen;
            tp.tapMoveTotal = 0;
        }
        if (activeCount > tp.maxFingers) tp.maxFingers = activeCount;

        if (activeCount >= 3) {
            // 3-finger swipe -> Mission Control (Ctrl+Up), App Expose (Ctrl+Down), Switch Space (Ctrl+Left/Right).
            tp.trackingOne = false;
            tp.trackingTwo = false;
            tp.tapCandidate = false;
            const int32_t cx = (xs[0] + xs[1] + xs[2]) / 3;
            const int32_t cy = (ys[0] + ys[1] + ys[2]) / 3;
            if (!tp.trackingThree) {
                tp.trackingThree = true;
                tp.threeFired = false;
                tp.threeStartX = cx;
                tp.threeStartY = cy;
            } else if (!tp.threeFired) {
                const int32_t tx = cx - tp.threeStartX;
                const int32_t ty = cy - tp.threeStartY;
                const int32_t ax = tx < 0 ? -tx : tx;
                const int32_t ay = ty < 0 ? -ty : ty;
                constexpr int32_t kSwipeThresh = 220;
                if (ax >= kSwipeThresh || ay >= kSwipeThresh) {
                    tp.threeFired = true;
                    if (ay >= ax) {
                        // Swipe up (ty < 0) -> Ctrl+Up (0x52 Mission Control), down -> Ctrl+Down (0x51 App Expose)
                        return emitCtrlArrow(ty < 0 ? 0x52u : 0x51u);
                    } else {
                        // Natural 3-finger swipe left (tx < 0) -> next space (Ctrl+Right 0x4f), right -> prev (Ctrl+Left 0x50)
                        return emitCtrlArrow(tx < 0 ? 0x4fu : 0x50u);
                    }
                }
            }
            return kIOReturnSuccess;
        }

        tp.trackingThree = false;
        if (activeCount == 1) {
            tp.trackingTwo = false;
            tp.accScrollX = tp.accScrollY = 0;
            if (tp.trackingOne && tp.oneId == ids[0]) {
                const int32_t rx = xs[0] - tp.lastX;
                const int32_t ry = ys[0] - tp.lastY;
                if (rx > -kJumpLimit && rx < kJumpLimit && ry > -kJumpLimit && ry < kJumpLimit) {
                    tp.tapMoveTotal += (rx < 0 ? -rx : rx) + (ry < 0 ? -ry : ry);
                    if (tp.tapMoveTotal > kTapMaxMove) tp.tapCandidate = false;
                    // 828 cpi macOS pointer consumes raw counts directly.
                    dx = rx;
                    dy = ry;
                }
            } else {
                tp.trackingOne = true;
                tp.oneId = ids[0];
                tp.accX = tp.accY = 0;
            }
            tp.lastX = xs[0];
            tp.lastY = ys[0];
        } else {
            // 2 fingers: two-finger vertical/horizontal scroll.
            tp.trackingOne = false;
            tp.accX = tp.accY = 0;
            const int32_t cx = (xs[0] + xs[1]) / 2;
            const int32_t cy = (ys[0] + ys[1]) / 2;
            if (tp.trackingTwo) {
                const int32_t rx = cx - tp.lastTwoX;
                const int32_t ry = cy - tp.lastTwoY;
                if (rx > -kJumpLimit && rx < kJumpLimit && ry > -kJumpLimit && ry < kJumpLimit) {
                    tp.tapMoveTotal += (rx < 0 ? -rx : rx) + (ry < 0 ? -ry : ry);
                    if (tp.tapMoveTotal > kTapMaxMove) tp.tapCandidate = false;
                    tp.accScrollX += rx;
                    tp.accScrollY += ry;
                    // Match macOS default Natural Scrolling (fingers down -> content down).
                    hpan   =  (tp.accScrollX / kScrollDiv);
                    vwheel = -(tp.accScrollY / kScrollDiv);
                    tp.accScrollX -= hpan * kScrollDiv;
                    tp.accScrollY += vwheel * kScrollDiv;
                }
            } else {
                tp.trackingTwo = true;
                tp.accScrollX = tp.accScrollY = 0;
            }
            tp.lastTwoX = cx;
            tp.lastTwoY = cy;
        }

        if (outButtons != tp.prevButtons || dx != 0 || dy != 0 || vwheel != 0 || hpan != 0) {
            tp.prevButtons = outButtons;
            return dispatchPointer(outButtons, dx, dy, vwheel, hpan);
        }
        return kIOReturnSuccess;
    }

    static IOReturn submitAction(OSObject *owner, void *bytes, void *length, void *, void *) {
        ShengKeyboardCover *self = OSDynamicCast(ShengKeyboardCover, owner);
        if (!self) return kIOReturnBadArgument;
        const uintptr_t count = reinterpret_cast<uintptr_t>(length);
        if (self->stopping || self->reporting) return kIOReturnNotReady;
        if (!self->inputReport || !count || count > kLongestReport) return kIOReturnBadArgument;
        auto *reportBytes = static_cast<uint8_t *>(bytes);
        if (!self->lidSensor && reportBytes[0] == WN8030_TOUCHPAD_ID && count == WN8030_TOUCHPAD_REPORT) {
            return self->handleTouchpadFrame(reportBytes);
        }
        return self->dispatchRawReport(reportBytes, count);
    }

    bool publishLidProperties() {
        auto *pairs = OSArray::withCapacity(1);
        auto *usage = OSDictionary::withCapacity(2);
        auto *pageValue = OSNumber::withNumber(kSmartCoverUsagePage, 32);
        auto *usageValue = OSNumber::withNumber(kSmartCoverLidUsage, 32);
        const bool ok = pairs && usage && pageValue && usageValue &&
            usage->setObject("BlessedUsagePage", pageValue) && usage->setObject("BlessedUsage", usageValue) &&
            pairs->setObject(usage) && setProperty("BlessedUsagePairs", pairs) && setProperty("Built-In", true);
        OSSafeReleaseNULL(usageValue);
        OSSafeReleaseNULL(pageValue);
        OSSafeReleaseNULL(usage);
        OSSafeReleaseNULL(pairs);
        return ok;
    }

public:
    using IOHIDDevice::getReport;
    using IOHIDDevice::setReport;
    void configureLidSensor() {lidSensor = true;}

    bool setLidState(bool closed) {
        if (!lidSensor || !gate) return false;
        __atomic_store_n(&lidClosed, closed ? 1 : 0, __ATOMIC_RELEASE);
        uint8_t report[] = {kLidReportId, static_cast<uint8_t>(closed)};
        return gate->runAction(&ShengKeyboardCover::submitAction, report,
                               reinterpret_cast<void *>(sizeof report)) == kIOReturnSuccess;
    }

    void submit(const uint8_t *bytes, uint32_t length) {
        if (!gate || !bytes || !length || !validInputLength(bytes, length)) return;
        uint8_t copy[kLongestReport];
        memcpy(copy, bytes, length);
        gate->runAction(&ShengKeyboardCover::submitAction, copy, reinterpret_cast<void *>(uintptr_t(length)));
    }
    void setEnabled(bool on) {
        const uint8_t value = on ? 1 : 0;
        __atomic_store_n(&enabled, value, __ATOMIC_RELEASE);
        // Do not emit Keyboard Power (0x07) on macOS: macOS interprets it as a held power button.
    }

    void setInitialBacklight(uint8_t brightness) {
        if (brightness <= WN8030_BACKLIGHT_MAX)
            __atomic_store_n(&backlight, brightness, __ATOMIC_RELEASE);
    }

    IOWorkLoop *getWorkLoop() const override {return inputLoop;}
    OSString *newTransportString() const override {return OSString::withCString("I2C");}
    OSString *newProductString() const override {return OSString::withCString(lidSensor ? "Smart Cover Sensor" : "Xiaomi Keyboard");}
    OSNumber *newVendorIDNumber() const override {return OSNumber::withNumber(kCoverVendor, 32);}
    OSNumber *newProductIDNumber() const override {return OSNumber::withNumber(lidSensor ? 0 : kCoverProduct, 32);}
    IOReturn newReportDescriptor(IOMemoryDescriptor **out) const override {
        if (!out) return kIOReturnBadArgument;
        *out = lidSensor ? IOBufferMemoryDescriptor::withBytes(kLidDescriptor, sizeof kLidDescriptor, kIODirectionNone)
                         : IOBufferMemoryDescriptor::withBytes(kDescriptor, sizeof kDescriptor, kIODirectionNone);
        return *out ? kIOReturnSuccess : kIOReturnNoMemory;
    }
    IOReturn getReport(IOMemoryDescriptor *report, IOHIDReportType type, IOOptionBits options) override {
        if (lidSensor) {
            if (!report || type != kIOHIDReportTypeInput || (options & 0xff) != kLidReportId) return kIOReturnUnsupported;
            const uint8_t bytes[] = {kLidReportId, __atomic_load_n(&lidClosed, __ATOMIC_ACQUIRE)};
            return report->writeBytes(0, bytes, sizeof bytes) == sizeof bytes ? kIOReturnSuccess : kIOReturnNoSpace;
        }
        if (!report || type != kIOHIDReportTypeFeature) return kIOReturnUnsupported;
        const uint8_t id = static_cast<uint8_t>(options & 0xff);
        uint8_t bytes[kBacklightReportSize] = {id};
        uint32_t length = 2;
        if (id == kPowerId) bytes[1] = __atomic_load_n(&enabled, __ATOMIC_ACQUIRE);
        else if (id == WN8030_TOUCHPAD_ID) bytes[1] = WN8030_TOUCHPAD_FINGERS;
        else if (id == kBacklightId) {
            const uint32_t state = __atomic_load_n(&backlight, __ATOMIC_ACQUIRE);
            for (unsigned i = 0; i != 4; ++i)
                bytes[1 + i] = static_cast<uint8_t>(state >> (i * 8));
            length = sizeof bytes;
        }
        else return kIOReturnUnsupported;
        if (report->writeBytes(0, bytes, length) != length)
            return kIOReturnNoSpace;
        // Element queries may provide a buffer sized for the longest input report.
        if (auto *buffer = OSDynamicCast(IOBufferMemoryDescriptor, report))
            buffer->setLength(length);
        __atomic_add_fetch(&native_keyboard_hid_stats[4], 1, __ATOMIC_RELAXED);
        return kIOReturnSuccess;
    }

    // The probe's worker applies each controller command outside the HID callbacks.
    IOReturn setReport(IOMemoryDescriptor *report, IOHIDReportType type, IOOptionBits options) override {
        if (lidSensor) return kIOReturnUnsupported;
        if (type != kIOHIDReportTypeOutput && type != kIOHIDReportTypeFeature)
            return kIOReturnUnsupported;
        if (!report || !report->getLength() || report->getLength() > kBacklightReportSize)
            return kIOReturnBadArgument;
        uint8_t bytes[kBacklightReportSize] = {};
        const IOByteCount length = report->getLength();
        if (report->readBytes(0, bytes, length) != length)
            return kIOReturnBadArgument;
        const uint8_t optionId = static_cast<uint8_t>(options & 0xff);
        const bool hasId = length == 2 || length == kBacklightReportSize;
        const uint8_t id = hasId ? bytes[0] : optionId;
        const uint8_t *data = bytes + (hasId ? 1 : 0);
        const IOByteCount payloadSize = length - (hasId ? 1 : 0);
        if (!id || (optionId && optionId != id))
            return kIOReturnBadArgument;
        if (type == kIOHIDReportTypeOutput) {
            if (id != WN8030_KEYBOARD_ID && id != kMicMuteId)
                return kIOReturnUnsupported;
            if (payloadSize != 1)
                return kIOReturnBadArgument;
            if (id == WN8030_KEYBOARD_ID)
                capsLockSink((data[0] & kCapsLockMask) != 0);
            else
                micMuteSink(data[0] & 1u);
        } else if (id == kBacklightId) {
            if (payloadSize != 4 || data[1] || data[0] > WN8030_BACKLIGHT_MAX)
                return kIOReturnBadArgument;
            const uint32_t state = data[0] | (uint32_t(data[2]) << 16) | (uint32_t(data[3]) << 24);
            const uint32_t previous = __atomic_exchange_n(&backlight, state, __ATOMIC_ACQ_REL);
            // CoreBrightness schedules increments itself. The controller accepts an immediate level.
            if (data[0] != (previous & 0xffu))
                backlightSink(data[0]);
        } else {
            return kIOReturnUnsupported;
        }
        __atomic_add_fetch(&native_keyboard_hid_stats[3], 1, __ATOMIC_RELAXED);
        return kIOReturnSuccess;
    }
    bool start(IOService *provider) override {
        inputLoop = IOWorkLoop::workLoop();
        if (!inputLoop) return false;
        gate = IOCommandGate::commandGate(this);
        if (!gate || inputLoop->addEventSource(gate) != kIOReturnSuccess) return false;
        gateAdded = true;
        inputReport = IOBufferMemoryDescriptor::withCapacity(kLongestReport, kIODirectionNone);
        if (!inputReport) return false;
        // The generic HID event personality, as for any keyboard; not built in.
        if (!setProperty("HIDDefaultBehavior", true) || (lidSensor && !publishLidProperties())) return false;
        if (!IOHIDDevice::start(provider)) return false;
        if (!lidSensor) {
            uint32_t mt2Mode = 1;
            PE_parse_boot_argn("uke-mt2", &mt2Mode, sizeof(mt2Mode));
            if (mt2Mode != 0) {
                auto *dev = new UkeMagicTrackpad;
                if (dev && dev->init() && dev->attach(provider)) {
                    if (dev->start(provider)) {
                        mt2 = dev;
                    } else {
                        dev->detach(provider);
                        dev->release();
                        IOLog("UKE MT2: start failed, falling back to pointer mode\n");
                    }
                } else {
                    OSSafeReleaseNULL(dev);
                    IOLog("UKE MT2: init/attach failed, falling back to pointer mode\n");
                }
            }
        }
        native_keyboard_hid_stats[0] = native_keyboard_hid_stats[0] + 1;
        return true;
    }
    void stop(IOService *provider) override {
        if (gateAdded) gate->runAction([](OSObject *owner, void *, void *, void *, void *) -> IOReturn {
            static_cast<ShengKeyboardCover *>(owner)->stopping = true;
            return kIOReturnSuccess;
        });
        if (mt2) {
            mt2->stop(provider);
            mt2->detach(provider);
            OSSafeReleaseNULL(mt2);
        }
        IOHIDDevice::stop(provider);
    }
    void free() override {
        if (gateAdded) inputLoop->removeEventSource(gate);
        OSSafeReleaseNULL(mt2);
        OSSafeReleaseNULL(inputReport);
        OSSafeReleaseNULL(gate);
        OSSafeReleaseNULL(inputLoop);
        IOHIDDevice::free();
    }
};
OSDefineMetaClassAndStructors(ShengKeyboardCover, IOHIDDevice)

extern "C" IOService *sheng_keyboard_cover_allocate(void) {return new ShengKeyboardCover;}
extern "C" IOService *uke_cover_sensor_allocate(void) {
    auto *sensor = new ShengKeyboardCover;
    if (sensor) sensor->configureLidSensor();
    return sensor;
}
extern "C" bool uke_cover_sensor_publish(IOService *device, bool closed) {
    auto *sensor = OSDynamicCast(ShengKeyboardCover, device);
    return sensor && sensor->setLidState(closed);
}
extern "C" void sheng_keyboard_cover_input(IOService *device, const uint8_t *report, uint32_t length) {
    ShengKeyboardCover *cover = OSDynamicCast(ShengKeyboardCover, device);
    if (cover) cover->submit(report, length);
}
extern "C" void sheng_keyboard_cover_enable(IOService *device, bool enabled) {
    ShengKeyboardCover *cover = OSDynamicCast(ShengKeyboardCover, device);
    if (cover) cover->setEnabled(enabled);
}
extern "C" void sheng_keyboard_cover_output_sink(void (*sink)(void *, uint8_t), void *context) {
    capsLockSink.set(sink, context);
}
extern "C" void sheng_keyboard_cover_mic_mute_sink(void (*sink)(void *, uint8_t), void *context) {
    micMuteSink.set(sink, context);
}
extern "C" void sheng_keyboard_cover_backlight_sink(void (*sink)(void *, uint8_t), void *context) {
    backlightSink.set(sink, context);
}
extern "C" void sheng_keyboard_cover_backlight_level(IOService *device, uint8_t brightness) {
    auto *cover = OSDynamicCast(ShengKeyboardCover, device);
    if (cover)
        cover->setInitialBacklight(brightness);
}
#else
// SPDX-License-Identifier: BSD-2-Clause-Patent
// iPadOS SmartCoverServiceFilter matches Keyboard, Touch Pad and Finger usage
// pairs on a single HID service. The contacts are Physical collections so
// they are included in DeviceUsagePairs. X/Y use centimetres for
// SurfaceDimensions. Keyboard Power controls the on-screen keyboard when
// the cover is folded away.
#include <IOKit/hid/IOHIDDevice.h>
#include "Wn8030.h"
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IOWorkLoop.h>
#include <IOKit/IOCommandGate.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/c++/OSString.h>
#include <libkern/c++/OSArray.h>
#include <libkern/c++/OSDictionary.h>

namespace {
constexpr uint8_t kPowerId = 0x07;
constexpr uint8_t kMicMuteId = 0x08;
constexpr uint8_t kSurfaceSwitchId = 0x1a;
constexpr uint8_t kBacklightId = 0x1b;
constexpr uint8_t kLidReportId = 0x1c;
constexpr uint32_t kSmartCoverUsagePage = 0xff09, kSmartCoverLidUsage = 2;
constexpr uint8_t kCapsLockMask = 1u << 1;
// iPad Magic Keyboard keyboard personality in the 24A446 collection.
constexpr uint32_t kMagicKeyboardVendor = 0x05ac, kMagicKeyboardProduct = 0x0450;
constexpr uint32_t kLongestReport = WN8030_TOUCHPAD_REPORT;
constexpr uint32_t kBacklightReportSize = 5;

// 24A446 BackBoard discovers HES via Apple Vendor / Smart Cover
// (ff00/29) and reads Keyboard events from ff09. Usage 2 is its
// single-sensor open trigger. Down means the magnet is engaged.
constexpr uint8_t kLidDescriptor[] = {
    0x06, 0x00, 0xff, 0x09, 0x29, 0xa1, 0x01, 0x85, kLidReportId,
    0x06, kSmartCoverUsagePage & 0xff, kSmartCoverUsagePage >> 8, 0x09, kSmartCoverLidUsage,
    0x15, 0x00, 0x25, 0x01, 0x75, 0x01, 0x95, 0x01, 0x81, 0x02,
    0x75, 0x07, 0x81, 0x03, 0xc0,
};

#define FINGER \
    0x05, 0x0d, 0x09, 0x22, 0xa1, 0x00, \
    0x09, 0x42, 0x09, 0x32, 0x09, 0x47, 0x15, 0x00, 0x25, 0x01, 0x75, 0x01, 0x95, 0x03, 0x81, 0x02, \
    0x95, 0x05, 0x81, 0x03, \
    0x09, 0x51, 0x26, 0xff, 0x00, 0x75, 0x08, 0x95, 0x01, 0x81, 0x02, \
    0x05, 0x01, 0x65, 0x11, 0x55, 0x0f, 0x75, 0x10, \
    0x09, 0x30, 0x26, WN8030_TOUCHPAD_X_MAX & 0xff, WN8030_TOUCHPAD_X_MAX >> 8, 0x45, WN8030_TOUCHPAD_X_MM, 0x81, 0x02, \
    0x09, 0x31, 0x26, WN8030_TOUCHPAD_Y_MAX & 0xff, WN8030_TOUCHPAD_Y_MAX >> 8, 0x45, WN8030_TOUCHPAD_Y_MM, 0x81, 0x02, \
    0x65, 0x00, 0x55, 0x00, 0x45, 0x00, \
    0xc0,
const uint8_t kDescriptor[] = {
    // Keyboard: 8 modifiers, a reserved byte, 6 keys (usages 0 to 0xa4); Caps Lock LED output.
    0x05, 0x01, 0x09, 0x06, 0xa1, 0x01, 0x85, 0x05,
    0x05, 0x07, 0x19, 0xe0, 0x29, 0xe7, 0x15, 0x00, 0x25, 0x01, 0x75, 0x01, 0x95, 0x08, 0x81, 0x02,
    0x95, 0x01, 0x75, 0x08, 0x81, 0x03,
    0x95, 0x01, 0x75, 0x01, 0x91, 0x03,
    0x05, 0x08, 0x09, 0x02, 0x91, 0x02,
    0x75, 0x06, 0x91, 0x03,
    0x05, 0x07, 0x19, 0x00, 0x2a, 0xa4, 0x00, 0x15, 0x00, 0x26, 0xa4, 0x00, 0x95, 0x06, 0x75, 0x08, 0x81, 0x00,
    // Keyboard Power: input and feature.
    0x85, kPowerId, 0x09, 0x66, 0x15, 0x00, 0x25, 0x01, 0x95, 0x01, 0x75, 0x01, 0x81, 0x02, 0x75, 0x07, 0x81, 0x03,
    0x09, 0x66, 0x75, 0x01, 0xb1, 0x02, 0x75, 0x07, 0xb1, 0x03,
    // System Microphone Mute LED.
    0x05, 0x08, 0x85, kMicMuteId, 0x09, 0x57, 0x75, 0x01, 0x91, 0x02, 0x75, 0x07, 0x91, 0x03,
    0xc0,
    // Consumer keys: one 16-bit usage, 0 to 0x380.
    0x05, 0x0c, 0x09, 0x01, 0xa1, 0x01, 0x85, 0x06,
    0x19, 0x00, 0x2a, 0x80, 0x03, 0x15, 0x00, 0x26, 0x80, 0x03, 0x75, 0x10, 0x95, 0x01, 0x81, 0x00,
    0xc0,
    // Touchpad: two buttons, three fingers (tip, in range, confidence, contact id, X 0..3199, Y 0..2135), contact count; the contact
    // count maximum as a feature.
    0x05, 0x0d, 0x09, 0x05, 0xa1, 0x01, 0x85, 0x19,
    0x05, 0x09, 0x19, 0x01, 0x29, 0x02, 0x15, 0x00, 0x25, 0x01, 0x75, 0x01, 0x95, 0x02, 0x81, 0x02,
    0x95, 0x06, 0x81, 0x03,
    FINGER FINGER FINGER
    0x05, 0x0d, 0x09, 0x54, 0x15, 0x00, 0x25, WN8030_TOUCHPAD_FINGERS, 0x75, 0x08, 0x95, 0x01, 0x81, 0x02,
    0x09, 0x55, 0xb1, 0x02,
    // Surface Switch selects button-only input.
    0x85, kSurfaceSwitchId, 0x09, 0x57, 0x25, 0x01, 0x75, 0x01, 0xb1, 0x02, 0x75, 0x07, 0xb1, 0x03,
    0xc0,
    // CoreBrightness matches Apple Vendor/Keyboard Backlight and requires
    // vendor page 0xff70 Feature usages 1 (level) and 2 (fade duration).
    0x06, 0x00, 0xff, 0x09, 0x0f, 0xa1, 0x01, 0x85, kBacklightId,
    0x06, 0x70, 0xff, 0x09, 0x01, 0x15, 0x00, 0x25, WN8030_BACKLIGHT_MAX, 0x75, 0x10, 0x95, 0x01, 0xb1, 0x02,
    0x09, 0x02, 0x26, 0xff, 0xff, 0xb1, 0x02,
    0xc0,
};
#undef FINGER

struct OutputSink {
    void (*callback)(void *, uint8_t);
    void *context;

    void set(void (*handler)(void *, uint8_t), void *ctx) {
        context = ctx;
        __atomic_store_n(&callback, handler, __ATOMIC_RELEASE);
    }

    void operator()(uint8_t value) const {
        auto handler = __atomic_load_n(&callback, __ATOMIC_ACQUIRE);
        if (handler)
            handler(context, value);
    }
};
OutputSink capsLockSink{}, micMuteSink{}, backlightSink{};

bool validInputLength(const uint8_t *bytes, uint32_t length) {
    switch (bytes[0]) {
    case WN8030_KEYBOARD_ID: return length == WN8030_KEYBOARD_REPORT;
    case WN8030_CONSUMER_ID: return length == WN8030_CONSUMER_REPORT;
    case kPowerId: return length == 2;
    case WN8030_TOUCHPAD_ID: return length == WN8030_TOUCHPAD_REPORT;
    default: return false;
    }
}
}  // namespace

// [0] devices started, [1] input reports, [2] failed input reports, [3] output reports, [4] feature reads, [5] last failure
extern "C" {volatile int32_t native_keyboard_hid_stats[6];}

class ShengKeyboardCover : public IOHIDDevice {
    OSDeclareDefaultStructors(ShengKeyboardCover)
    IOWorkLoop *inputLoop = nullptr;
    IOCommandGate *gate = nullptr;
    uint8_t enabled = 1;
    uint8_t surfaceEnabled = 1;
    uint8_t lidClosed = 0;
    bool lidSensor = false;
    uint32_t backlight = 0;
    IOBufferMemoryDescriptor *inputReport = nullptr;
    bool gateAdded = false, stopping = false, reporting = false;

    static IOReturn submitAction(OSObject *owner, void *bytes, void *length, void *, void *) {
        ShengKeyboardCover *self = OSDynamicCast(ShengKeyboardCover, owner);
        if (!self) return kIOReturnBadArgument;
        const uintptr_t count = reinterpret_cast<uintptr_t>(length);
        if (self->stopping || self->reporting) return kIOReturnNotReady;
        if (!self->inputReport || !count || count > kLongestReport) return kIOReturnBadArgument;
        auto *reportBytes = static_cast<uint8_t *>(bytes);
        if (reportBytes[0] == WN8030_TOUCHPAD_ID && !__atomic_load_n(&self->surfaceEnabled, __ATOMIC_ACQUIRE)) {
            for (unsigned i = 0; i < WN8030_TOUCHPAD_FINGERS; ++i)
                reportBytes[2 + 6 * i] = 0;
            reportBytes[WN8030_TOUCHPAD_REPORT - 1] = 0;
        }
        // The gate serializes producers. handleReport and its interface callbacks consume/copy the bytes before returning.
        // A recursive callback must not overwrite a descriptor that is still being consumed.
        self->reporting = true;
        self->inputReport->setLength(count);
        const IOReturn result = self->inputReport->writeBytes(0, bytes, count) == count
            ? self->handleReport(self->inputReport, kIOHIDReportTypeInput, 0) : kIOReturnNoSpace;
        self->reporting = false;
        if (result) {native_keyboard_hid_stats[2] = native_keyboard_hid_stats[2] + 1; native_keyboard_hid_stats[5] = result;}
        else native_keyboard_hid_stats[1] = native_keyboard_hid_stats[1] + 1;
        return result;
    }

    bool publishLidProperties() {
        auto *pairs = OSArray::withCapacity(1);
        auto *usage = OSDictionary::withCapacity(2);
        auto *pageValue = OSNumber::withNumber(kSmartCoverUsagePage, 32);
        auto *usageValue = OSNumber::withNumber(kSmartCoverLidUsage, 32);
        const bool ok = pairs && usage && pageValue && usageValue &&
            usage->setObject("BlessedUsagePage", pageValue) && usage->setObject("BlessedUsage", usageValue) &&
            pairs->setObject(usage) && setProperty("BlessedUsagePairs", pairs) && setProperty("Built-In", true);
        OSSafeReleaseNULL(usageValue);
        OSSafeReleaseNULL(pageValue);
        OSSafeReleaseNULL(usage);
        OSSafeReleaseNULL(pairs);
        return ok;
    }

public:
    using IOHIDDevice::getReport;
    using IOHIDDevice::setReport;
    void configureLidSensor() {lidSensor = true;}

    bool setLidState(bool closed) {
        if (!lidSensor || !gate) return false;
        __atomic_store_n(&lidClosed, closed ? 1 : 0, __ATOMIC_RELEASE);
        uint8_t report[] = {kLidReportId, static_cast<uint8_t>(closed)};
        return gate->runAction(&ShengKeyboardCover::submitAction, report,
                               reinterpret_cast<void *>(sizeof report)) == kIOReturnSuccess;
    }

    void submit(const uint8_t *bytes, uint32_t length) {
        if (!gate || !bytes || !length || !validInputLength(bytes, length)) return;
        uint8_t copy[kLongestReport];
        memcpy(copy, bytes, length);
        gate->runAction(&ShengKeyboardCover::submitAction, copy, reinterpret_cast<void *>(uintptr_t(length)));
    }
    void setEnabled(bool on) {
        const uint8_t value = on ? 1 : 0;
        __atomic_store_n(&enabled, value, __ATOMIC_RELEASE);
        const uint8_t report[2] = {kPowerId, value};
        submit(report, sizeof report);
    }

    void setInitialBacklight(uint8_t brightness) {
        if (brightness <= WN8030_BACKLIGHT_MAX)
            __atomic_store_n(&backlight, brightness, __ATOMIC_RELEASE);
    }

    IOWorkLoop *getWorkLoop() const override {return inputLoop;}
    OSString *newTransportString() const override {return OSString::withCString("I2C");}
    OSString *newProductString() const override {return OSString::withCString(lidSensor ? "Smart Cover Sensor" : "Magic Keyboard");}
    OSNumber *newVendorIDNumber() const override {return OSNumber::withNumber(lidSensor ? 0x15d9 : kMagicKeyboardVendor, 32);}
    OSNumber *newProductIDNumber() const override {return OSNumber::withNumber(lidSensor ? 0 : kMagicKeyboardProduct, 32);}
    IOReturn newReportDescriptor(IOMemoryDescriptor **out) const override {
        if (!out) return kIOReturnBadArgument;
        *out = lidSensor ? IOBufferMemoryDescriptor::withBytes(kLidDescriptor, sizeof kLidDescriptor, kIODirectionNone)
                         : IOBufferMemoryDescriptor::withBytes(kDescriptor, sizeof kDescriptor, kIODirectionNone);
        return *out ? kIOReturnSuccess : kIOReturnNoMemory;
    }
    IOReturn getReport(IOMemoryDescriptor *report, IOHIDReportType type, IOOptionBits options) override {
        if (lidSensor) {
            if (!report || type != kIOHIDReportTypeInput || (options & 0xff) != kLidReportId) return kIOReturnUnsupported;
            const uint8_t bytes[] = {kLidReportId, __atomic_load_n(&lidClosed, __ATOMIC_ACQUIRE)};
            return report->writeBytes(0, bytes, sizeof bytes) == sizeof bytes ? kIOReturnSuccess : kIOReturnNoSpace;
        }
        if (!report || type != kIOHIDReportTypeFeature) return kIOReturnUnsupported;
        const uint8_t id = static_cast<uint8_t>(options & 0xff);
        uint8_t bytes[kBacklightReportSize] = {id};
        uint32_t length = 2;
        if (id == kPowerId) bytes[1] = __atomic_load_n(&enabled, __ATOMIC_ACQUIRE);
        else if (id == WN8030_TOUCHPAD_ID) bytes[1] = WN8030_TOUCHPAD_FINGERS;
        else if (id == kSurfaceSwitchId) bytes[1] = __atomic_load_n(&surfaceEnabled, __ATOMIC_ACQUIRE);
        else if (id == kBacklightId) {
            const uint32_t state = __atomic_load_n(&backlight, __ATOMIC_ACQUIRE);
            for (unsigned i = 0; i != 4; ++i)
                bytes[1 + i] = static_cast<uint8_t>(state >> (i * 8));
            length = sizeof bytes;
        }
        else return kIOReturnUnsupported;
        if (report->writeBytes(0, bytes, length) != length)
            return kIOReturnNoSpace;
        // Element queries may provide a buffer sized for the longest input report.
        if (auto *buffer = OSDynamicCast(IOBufferMemoryDescriptor, report))
            buffer->setLength(length);
        __atomic_add_fetch(&native_keyboard_hid_stats[4], 1, __ATOMIC_RELAXED);
        return kIOReturnSuccess;
    }

    // The probe's worker applies each controller command outside the HID callbacks.
    IOReturn setReport(IOMemoryDescriptor *report, IOHIDReportType type, IOOptionBits options) override {
        if (lidSensor) return kIOReturnUnsupported;
        if (type != kIOHIDReportTypeOutput && type != kIOHIDReportTypeFeature)
            return kIOReturnUnsupported;
        if (!report || !report->getLength() || report->getLength() > kBacklightReportSize)
            return kIOReturnBadArgument;
        uint8_t bytes[kBacklightReportSize] = {};
        const IOByteCount length = report->getLength();
        if (report->readBytes(0, bytes, length) != length)
            return kIOReturnBadArgument;
        const uint8_t optionId = static_cast<uint8_t>(options & 0xff);
        const bool hasId = length == 2 || length == kBacklightReportSize;
        const uint8_t id = hasId ? bytes[0] : optionId;
        const uint8_t *data = bytes + (hasId ? 1 : 0);
        const IOByteCount payloadSize = length - (hasId ? 1 : 0);
        if (!id || (optionId && optionId != id))
            return kIOReturnBadArgument;
        if (type == kIOHIDReportTypeOutput) {
            if (id != WN8030_KEYBOARD_ID && id != kMicMuteId)
                return kIOReturnUnsupported;
            if (payloadSize != 1)
                return kIOReturnBadArgument;
            if (id == WN8030_KEYBOARD_ID)
                capsLockSink((data[0] & kCapsLockMask) != 0);
            else
                micMuteSink(data[0] & 1u);
        } else if (id == kSurfaceSwitchId) {
            if (payloadSize != 1)
                return kIOReturnBadArgument;
            __atomic_store_n(&surfaceEnabled, data[0] & 1u, __ATOMIC_RELEASE);
        } else if (id == kBacklightId) {
            if (payloadSize != 4 || data[1] || data[0] > WN8030_BACKLIGHT_MAX)
                return kIOReturnBadArgument;
            const uint32_t state = data[0] | (uint32_t(data[2]) << 16) | (uint32_t(data[3]) << 24);
            const uint32_t previous = __atomic_exchange_n(&backlight, state, __ATOMIC_ACQ_REL);
            // CoreBrightness schedules increments itself. The controller accepts an immediate level.
            if (data[0] != (previous & 0xffu))
                backlightSink(data[0]);
        } else {
            return kIOReturnUnsupported;
        }
        __atomic_add_fetch(&native_keyboard_hid_stats[3], 1, __ATOMIC_RELAXED);
        return kIOReturnSuccess;
    }
    bool start(IOService *provider) override {
        inputLoop = IOWorkLoop::workLoop();
        if (!inputLoop) return false;
        gate = IOCommandGate::commandGate(this);
        if (!gate || inputLoop->addEventSource(gate) != kIOReturnSuccess) return false;
        gateAdded = true;
        inputReport = IOBufferMemoryDescriptor::withCapacity(kLongestReport, kIODirectionNone);
        if (!inputReport) return false;
        // The generic HID event personality, as for any keyboard; not built in.
        if (!setProperty("HIDDefaultBehavior", true) || (lidSensor && !publishLidProperties())) return false;
        if (!IOHIDDevice::start(provider)) return false;
        native_keyboard_hid_stats[0] = native_keyboard_hid_stats[0] + 1;
        return true;
    }
    void stop(IOService *provider) override {
        if (gateAdded) gate->runAction([](OSObject *owner, void *, void *, void *, void *) -> IOReturn {
            static_cast<ShengKeyboardCover *>(owner)->stopping = true;
            return kIOReturnSuccess;
        });
        IOHIDDevice::stop(provider);
    }
    void free() override {
        if (gateAdded) inputLoop->removeEventSource(gate);
        OSSafeReleaseNULL(inputReport);
        OSSafeReleaseNULL(gate);
        OSSafeReleaseNULL(inputLoop);
        IOHIDDevice::free();
    }
};
OSDefineMetaClassAndStructors(ShengKeyboardCover, IOHIDDevice)

extern "C" IOService *sheng_keyboard_cover_allocate(void) {return new ShengKeyboardCover;}
extern "C" IOService *uke_cover_sensor_allocate(void) {
    auto *sensor = new ShengKeyboardCover;
    if (sensor) sensor->configureLidSensor();
    return sensor;
}
extern "C" bool uke_cover_sensor_publish(IOService *device, bool closed) {
    auto *sensor = OSDynamicCast(ShengKeyboardCover, device);
    return sensor && sensor->setLidState(closed);
}
extern "C" void sheng_keyboard_cover_input(IOService *device, const uint8_t *report, uint32_t length) {
    ShengKeyboardCover *cover = OSDynamicCast(ShengKeyboardCover, device);
    if (cover) cover->submit(report, length);
}
extern "C" void sheng_keyboard_cover_enable(IOService *device, bool enabled) {
    ShengKeyboardCover *cover = OSDynamicCast(ShengKeyboardCover, device);
    if (cover) cover->setEnabled(enabled);
}
extern "C" void sheng_keyboard_cover_output_sink(void (*sink)(void *, uint8_t), void *context) {
    capsLockSink.set(sink, context);
}
extern "C" void sheng_keyboard_cover_mic_mute_sink(void (*sink)(void *, uint8_t), void *context) {
    micMuteSink.set(sink, context);
}
extern "C" void sheng_keyboard_cover_backlight_sink(void (*sink)(void *, uint8_t), void *context) {
    backlightSink.set(sink, context);
}
extern "C" void sheng_keyboard_cover_backlight_level(IOService *device, uint8_t brightness) {
    auto *cover = OSDynamicCast(ShengKeyboardCover, device);
    if (cover)
        cover->setInitialBacklight(brightness);
}
#endif
