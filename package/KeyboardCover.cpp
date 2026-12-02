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
