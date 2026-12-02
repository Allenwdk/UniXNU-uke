// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "UkeClassRegistration.h"
#include "UkeMotionHid.h"
#include "UkeMotionReport.h"

#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IOLib.h>
#include <IOKit/hid/IOHIDDevice.h>
#include <kern/clock.h>
#include <kern/thread_call.h>
#include <libkern/c++/OSKext.h>
#include <mach/kmod.h>
#include <pexpert/pexpert.h>

extern kmod_info_t g_kernel_kmod_info;
extern "C" kern_return_t OSKextLoadKextWithIdentifier(const char *);
extern "C" void uke_motion_hid_static_init(void) __asm__("__GLOBAL__sub_I_UkeMotionHid.cpp");

namespace {
using namespace uke_motion;

constexpr uint32_t kOrientationInterval = 40000;
constexpr unsigned kOrientationDevice = UkeMotionSensorCount;
constexpr uint8_t kSampleReport = 1;
constexpr uint8_t kIntervalReport = 2;
constexpr uint8_t kOrientationReport = 3;
constexpr unsigned kBufferCount = 64;
constexpr unsigned kDrainCount = 32;

// Sensor page pairs are listed in 24A446's IOHIDEventDriverSafeBoot
// personalities: Sensor/Accelerometer3D, Sensor/Gyrometer and Orientation.
// IOHIDEventDriver applies the unit exponent to the physical range.
#define MOTION_VECTOR(collection, x, y, z) \
    0x05, 0x20, 0x09, collection, 0xa1, 0x00, 0x85, kSampleReport, \
    0x0a, x, 0x04, 0x0a, y, 0x04, 0x0a, z, 0x04, \
    0x17, 0xc0, 0xbd, 0xf0, 0xff, 0x27, 0x40, 0x42, 0x0f, 0x00, \
    0x37, 0xc0, 0xbd, 0xf0, 0xff, 0x47, 0x40, 0x42, 0x0f, 0x00, \
    0x55, 0x0c, 0x75, 0x20, 0x95, 0x03, 0x81, 0x02
#define MOTION_INTERVAL \
    0x85, kIntervalReport, 0x0a, 0x0e, 0x03, 0x15, 0x00, \
    0x27, 0x40, 0x42, 0x0f, 0x00, 0x35, 0x00, \
    0x47, 0x40, 0x42, 0x0f, 0x00, 0x55, 0x00, \
    0x75, 0x20, 0x95, 0x01, 0xb1, 0x02
#define MOTION_ORIENTATION(collectionType) \
    0x05, 0x20, 0x09, 0x8a, 0xa1, collectionType, 0x85, kOrientationReport, \
    0x06, 0x0c, 0xff, 0x19, 0x65, 0x29, 0x68, \
    0x15, 0x00, 0x25, 0x01, 0x75, 0x01, 0x95, 0x04, 0x81, 0x02, \
    0x75, 0x04, 0x95, 0x01, 0x81, 0x03, 0xc0

// Use the OEM Apple Vendor identity for matching and the standard Sensor
// collections for report parsing. BackBoard uses the accelerometer sender.
constexpr uint8_t accelDescriptor[] = {
    0x06, 0x00, 0xff, 0x09, 0x03, 0xa1, 0x01,
    MOTION_VECTOR(0x73, 0x53, 0x54, 0x55), MOTION_INTERVAL, 0xc0,
    MOTION_ORIENTATION(0x00), 0xc0
};
constexpr uint8_t gyroDescriptor[] = {
    0x06, 0x00, 0xff, 0x09, 0x09, 0xa1, 0x01,
    MOTION_VECTOR(0x7a, 0x57, 0x58, 0x59), MOTION_INTERVAL, 0xc0, 0xc0
};
// Core Motion subscribes to an orientation service with this primary usage.
constexpr uint8_t orientationDescriptor[] = {
    MOTION_ORIENTATION(0x01)
};
#undef MOTION_ORIENTATION
#undef MOTION_INTERVAL
#undef MOTION_VECTOR
}

class UkeMotionHid final : public IOHIDDevice {
    OSDeclareDefaultStructors(UkeMotionHid)

    unsigned kind = UkeMotionAccel;
    uint32_t interval = 0;
    uint64_t lastDelivered = 0;
    unsigned loggedReports = 0;
    uint64_t intervalTicks = 0;
    Orientation lastOrientation = Orientation::Unknown;
    uint64_t lastOrientationTicks = 0;
    volatile uint8_t lastOrientationBits = 0;

    IOReturn submit(const uint8_t *bytes, size_t size, uint64_t ticks)
    {
        auto *buffer = IOBufferMemoryDescriptor::withBytes(bytes, size, kIODirectionNone);
        if (!buffer)
            return kIOReturnNoMemory;
        const IOReturn result = handleReportWithTime(ticks, buffer, kIOHIDReportTypeInput, 0);
        buffer->release();
        const unsigned reportBit = 1u << bytes[0];
        if (!(loggedReports & reportBit)) {
            loggedReports |= reportBit;
            IOLog("UKE MOTION: HID first report sensor=%u id=%u rc=%x ticks=%llu\n",
                kind, unsigned(bytes[0]), result, ticks);
        }
        return result;
    }

public:
    void setKind(unsigned value) { kind = value; }

    bool start(IOService *provider) override
    {
        const char *name = kind == UkeMotionAccel ? "Uke Accelerometer" :
            kind == UkeMotionGyro ? "Uke Gyroscope" : "Uke Orientation";
        return setProperty("HIDDefaultBehavior", true) &&
            setProperty("Built-In", true) &&
            setProperty("Product", name) &&
            setProperty("Transport", "SSC") &&
            IOHIDDevice::start(provider);
    }

    IOReturn newReportDescriptor(IOMemoryDescriptor **out) const override
    {
        const uint8_t *desc = accelDescriptor;
        size_t length = sizeof(accelDescriptor);
        if (!out)
            return kIOReturnBadArgument;
        if (kind == UkeMotionGyro) {
            desc = gyroDescriptor;
            length = sizeof(gyroDescriptor);
        } else if (kind == kOrientationDevice) {
            desc = orientationDescriptor;
            length = sizeof(orientationDescriptor);
        }
        *out = IOBufferMemoryDescriptor::withBytes(desc, length, kIODirectionNone);
        return *out ? kIOReturnSuccess : kIOReturnNoMemory;
    }

    IOReturn setReport(IOMemoryDescriptor *report, IOHIDReportType type, IOOptionBits options) override
    {
        if (kind == kOrientationDevice || type != kIOHIDReportTypeFeature || (options & 0xff) != kIntervalReport)
            return kIOReturnUnsupported;
        uint8_t bytes[5];
        if (!report || report->getLength() != sizeof(bytes) ||
            report->readBytes(0, bytes, sizeof(bytes)) != sizeof(bytes) || bytes[0] != kIntervalReport)
            return kIOReturnBadArgument;
        const uint32_t requested = get32(bytes + 1);
        if (requested > 1000000)
            return kIOReturnBadArgument;
        uint64_t ticks;
        clock_interval_to_absolutetime_interval(requested, NSEC_PER_USEC, &ticks);
        __atomic_store_n(&intervalTicks, ticks, __ATOMIC_RELEASE);
        const auto previous = __atomic_exchange_n(&interval, requested, __ATOMIC_ACQ_REL);
        const uint32_t target = kind == UkeMotionAccel && (!requested || requested > kOrientationInterval) ?
            kOrientationInterval : requested;
        uke_motion_set_interval(kind, target);
        if (previous != requested)
            IOLog("UKE MOTION: report interval sensor=%u requested=%u ssc=%u\n", kind, requested, target);
        return kIOReturnSuccess;
    }

    IOReturn getReport(IOMemoryDescriptor *report, IOHIDReportType type, IOOptionBits options) override
    {
        if (type == kIOHIDReportTypeInput && (options & 0xff) == kOrientationReport && kind != UkeMotionGyro) {
            if (!report || report->getLength() < 2)
                return kIOReturnBadArgument;
            const uint8_t bytes[2] = {kOrientationReport, __atomic_load_n(&lastOrientationBits, __ATOMIC_ACQUIRE)};
            if (report->writeBytes(0, bytes, sizeof(bytes)) != sizeof(bytes))
                return kIOReturnIOError;
            if (auto *buffer = OSDynamicCast(IOBufferMemoryDescriptor, report))
                buffer->setLength(sizeof(bytes));
            return kIOReturnSuccess;
        }
        if (kind == kOrientationDevice || type != kIOHIDReportTypeFeature || (options & 0xff) != kIntervalReport)
            return kIOReturnUnsupported;
        if (!report || report->getLength() < 5)
            return kIOReturnBadArgument;
        uint8_t bytes[5] = {kIntervalReport};
        put32(bytes + 1, __atomic_load_n(&interval, __ATOMIC_ACQUIRE));
        return report->writeBytes(0, bytes, sizeof(bytes)) == sizeof(bytes) ?
            kIOReturnSuccess : kIOReturnIOError;
    }

    void sample(const int64_t values[3], uint64_t ticks)
    {
        const uint32_t active = __atomic_load_n(&interval, __ATOMIC_ACQUIRE);
        const uint64_t period = __atomic_load_n(&intervalTicks, __ATOMIC_ACQUIRE);
        // Round down the software interval slightly when the DSP's negotiated
        // rate is close to the request. This avoids halving a jittery stream.
        if (!active || ticks <= lastDelivered || (lastDelivered && ticks - lastDelivered < period - period / 8))
            return;
        uint8_t report[13] = {kSampleReport};
        for (unsigned axis = 0; axis < 3; ++axis)
            put32(report + 1 + 4 * axis, static_cast<uint32_t>(reportValue(values[axis], kind == UkeMotionGyro)));
        if (submit(report, sizeof(report), ticks) == kIOReturnSuccess)
            lastDelivered = ticks;
    }

    void resetOrientation()
    {
        lastOrientationTicks = 0;
        __atomic_store_n(&lastOrientationBits, 0, __ATOMIC_RELEASE);
    }

    void orientation(Orientation pose, uint64_t ticks)
    {
        const uint8_t report[] = {kOrientationReport, orientationBits(pose)};
        if (!report[1] || ticks <= lastOrientationTicks)
            return;
        const bool samePose = pose == lastOrientation;
        if (samePose && lastOrientationTicks)
            return;
        if (samePose) {
            // The event driver emits direction changes on a rising bit only.
            // Clear the bit so a late subscriber receives the settled pose.
            const uint8_t cleared[] = {kOrientationReport, 0};
            if (submit(cleared, sizeof(cleared), ticks - 1) != kIOReturnSuccess)
                return;
        }
        if (submit(report, sizeof(report), ticks) != kIOReturnSuccess)
            return;
        if (!samePose || !lastOrientationTicks)
            IOLog("UKE MOTION: orientation pose=%u sensor=%u ticks=%llu\n", unsigned(pose), kind, ticks);
        lastOrientation = pose;
        lastOrientationTicks = ticks;
        __atomic_store_n(&lastOrientationBits, report[1], __ATOMIC_RELEASE);
    }
};

OSDefineMetaClassAndStructors(UkeMotionHid, IOHIDDevice)

namespace {
struct Sample {
    int64_t xyz[3];
    uint64_t ticks;
    unsigned sensor;
    uint32_t generation;
};

IOLock *gLock;
thread_call_t gWorker;
IOService *gProvider;
UkeMotionHid *gDevices[UkeMotionSensorCount];
UkeMotionHid *gOrientationDevice;
bool gPresent[UkeMotionSensorCount];
bool gLastPresent[UkeMotionSensorCount];
uint32_t gGeneration[UkeMotionSensorCount];
uint32_t gLastGeneration[UkeMotionSensorCount];
Sample gQueue[kBufferCount];
unsigned gRead, gCount;
uint64_t gSettleTicks;
OrientationFilter gOrientation;

UkeMotionHid *startDevice(unsigned sensor)
{
    auto *device = new UkeMotionHid;
    if (!device)
        return nullptr;
    device->setKind(sensor);
    const bool attached = device->init() && device->attach(gProvider);
    if (!attached || !device->start(gProvider)) {
        if (attached)
            device->detach(gProvider);
        device->release();
        IOLog("UKE MOTION: HID attach failed sensor=%u\n", sensor);
        return nullptr;
    }
    IOLog("UKE MOTION: HID published sensor=%u service=%llu\n", sensor, device->getRegistryEntryID());
    return device;
}

void drain(thread_call_param_t, thread_call_param_t)
{
    for (unsigned sensor = 0; sensor < UkeMotionSensorCount; ++sensor) {
        IOLockLock(gLock);
        const bool present = gPresent[sensor];
        const uint32_t generation = gGeneration[sensor];
        IOLockUnlock(gLock);
        if (generation == gLastGeneration[sensor])
            continue;
        gLastGeneration[sensor] = generation;
        if (present && !gDevices[sensor])
            gDevices[sensor] = startDevice(sensor);
        if (gDevices[sensor])
            gDevices[sensor]->setProperty("UkeMotionAvailable", present);
        if (sensor == UkeMotionAccel) {
            gOrientation = {};
            if (gDevices[sensor])
                gDevices[sensor]->resetOrientation();
            if (present && !gOrientationDevice)
                gOrientationDevice = startDevice(kOrientationDevice);
            if (gOrientationDevice) {
                gOrientationDevice->setProperty("UkeMotionAvailable", present);
                gOrientationDevice->resetOrientation();
            }
        }
        gLastPresent[sensor] = present;
    }
    for (unsigned drained = 0; drained < kDrainCount; ++drained) {
        IOLockLock(gLock);
        if (!gCount) {
            IOLockUnlock(gLock);
            return;
        }
        const Sample sample = gQueue[gRead];
        gRead = (gRead + 1) % kBufferCount;
        --gCount;
        const bool valid = gPresent[sample.sensor] && gLastPresent[sample.sensor] &&
            gGeneration[sample.sensor] == sample.generation && gLastGeneration[sample.sensor] == sample.generation;
        IOLockUnlock(gLock);
        if (!valid)
            continue;
        auto *device = gDevices[sample.sensor];
        if (device)
            device->sample(sample.xyz, sample.ticks);
        if (sample.sensor == UkeMotionAccel) {
            const Orientation next = gOrientation.sample(sample.xyz, sample.ticks, gSettleTicks);
            if (next != Orientation::Unknown)
                gOrientation.committed = next;
            if (device)
                device->orientation(gOrientation.committed, sample.ticks);
            if (gOrientationDevice)
                gOrientationDevice->orientation(gOrientation.committed, sample.ticks);
        }
    }
    thread_call_enter(gWorker);
}
}

extern "C" void uke_motion_hid_start(void)
{
    unsigned enabled = 1;
    PE_parse_boot_argn("uke-motion", &enabled, sizeof(enabled));
    if (!enabled || __atomic_load_n(&gWorker, __ATOMIC_ACQUIRE))
        return;
    const kern_return_t hidStatus = OSKextLoadKextWithIdentifier("com.apple.iokit.IOHIDFamily");
    if (hidStatus) {
        IOLog("UKE MOTION: IOHIDFamily load failed rc=%x\n", hidStatus);
        return;
    }
    const kern_return_t matchStatus = OSKext::loadKextWithIdentifier("com.apple.iokit.IOHIDEventDriver",
        true, false, kOSKextExcludeNone, kOSKextExcludeNone, nullptr);
    const OSSymbol *name = OSSymbol::withCString("IOHIDDevice");
    const OSMetaClass *base = name ? OSMetaClass::getMetaClassWithName(name) : nullptr;
    OSSafeReleaseNULL(name);
    if (!base || base->getClassSize() != sizeof(IOHIDDevice)) {
        IOLog("UKE MOTION: IOHIDDevice ABI unavailable matching=%x\n", matchStatus);
        return;
    }
    OSDictionary *match = IOService::serviceMatching("IOHIDResource");
    gProvider = match ? IOService::waitForMatchingService(match, 5000000000ULL) : nullptr;
    OSSafeReleaseNULL(match);
    if (!gProvider) {
        IOLog("UKE MOTION: IOKit resource unavailable\n");
        return;
    }
    void *handle = ukeClassBegin(g_kernel_kmod_info.name);
    if (!handle) {
        OSSafeReleaseNULL(gProvider);
        return;
    }
    uke_motion_hid_static_init();
    if (ukeClassEnd(handle)) {
        IOLog("UKE MOTION: HID class registration failed\n");
        OSSafeReleaseNULL(gProvider);
        return;
    }
    gLock = IOLockAlloc();
    thread_call_t worker = gLock ? thread_call_allocate_with_options(drain, nullptr,
        THREAD_CALL_PRIORITY_KERNEL, THREAD_CALL_OPTIONS_ONCE) : nullptr;
    if (!worker) {
        if (gLock) IOLockFree(gLock);
        gLock = nullptr;
        OSSafeReleaseNULL(gProvider);
        return;
    }
    clock_interval_to_absolutetime_interval(180, NSEC_PER_MSEC, &gSettleTicks);
    __atomic_store_n(&gWorker, worker, __ATOMIC_RELEASE);
    IOLog("UKE MOTION: HID ready matching=%x\n", matchStatus);
    uke_motion_set_interval(UkeMotionAccel, kOrientationInterval);
}

extern "C" void uke_motion_hid_available(unsigned sensor, bool available)
{
    const thread_call_t worker = __atomic_load_n(&gWorker, __ATOMIC_ACQUIRE);
    if (!worker || sensor >= UkeMotionSensorCount)
        return;
    IOLockLock(gLock);
    const bool changed = gPresent[sensor] != available;
    if (changed) {
        gPresent[sensor] = available;
        ++gGeneration[sensor];
    }
    IOLockUnlock(gLock);
    if (changed)
        thread_call_enter(worker);
}

extern "C" void uke_motion_hid_sample(unsigned sensor, const int64_t xyz[3], uint64_t ticks)
{
    const thread_call_t worker = __atomic_load_n(&gWorker, __ATOMIC_ACQUIRE);
    if (!worker || sensor >= UkeMotionSensorCount || !xyz || !ticks)
        return;
    IOLockLock(gLock);
    if (!gPresent[sensor]) {
        IOLockUnlock(gLock);
        return;
    }
    if (gCount == kBufferCount) {
        gRead = (gRead + 1) % kBufferCount;
        --gCount;
    }
    gQueue[(gRead + gCount) % kBufferCount] = {{xyz[0], xyz[1], xyz[2]}, ticks, sensor, gGeneration[sensor]};
    ++gCount;
    IOLockUnlock(gLock);
    thread_call_enter(worker);
}
