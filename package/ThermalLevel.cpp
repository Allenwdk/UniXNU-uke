// SPDX-License-Identifier: BSD-2-Clause-Patent
// Publishes SM7675 die temperatures as macOS thermal pressure level (AppleSMCSensorDispatcher mTPL)
// for thermalmonitord. Enabled by default when ThermalProbe is active (`thermal-level=0` disables).
#include <IOKit/IOService.h>
#include <IOKit/IOUserClient.h>
#include <IOKit/IOKitKeys.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOPlatformExpert.h>
#include <libkern/c++/OSSymbol.h>
#include <kern/clock.h>
#include <mach/kmod.h>
#include <mach/mach_time.h>
#include <pexpert/pexpert.h>
#include "ThermalLevel.h"

extern kmod_info_t g_kernel_kmod_info;
extern "C" {
extern volatile uint32_t native_thermal_info[9];
extern volatile int32_t native_thermal_now[THERMAL_GROUPS];
void sheng_thermal_sample(void);
int proc_selfpid(void);
void sheng_thermal_level_static_init(void) __asm__("__GLOBAL__sub_I_ThermalLevel.cpp");
volatile int32_t native_thermal_level_state;
void sheng_thermal_level_probe(void);
unsigned sheng_thermal_level_row(char *row, unsigned size);
}

namespace {
constexpr uint64_t kMinIntervalNs = 500 * 1000 * 1000ull;
IOLock *gLock;
thermal_level_state gLevel;
thermal_level_use gUse;
uint64_t gLastAbs, gMinIntervalAbs;

unsigned currentLevel() {
    const uint64_t now = mach_absolute_time();
    if (gLevel.rounds && now - gLastAbs < gMinIntervalAbs) return gLevel.level;
    gLastAbs = now;
    int32_t groups[THERMAL_GROUPS];
    for (unsigned g = 0; g < THERMAL_GROUPS; ++g) groups[g] = THERMAL_NONE;
    sheng_thermal_sample();
    const bool sampled = native_thermal_info[0] == 2;
    const uint32_t samples = native_thermal_info[1];
    for (unsigned g = 0; g < THERMAL_GROUPS; ++g) groups[g] = native_thermal_now[g];
    return thermal_level_step(&gLevel, groups, sampled, samples);
}
}  // namespace

class AppleSMCSensorDispatcher : public IOService {
    OSDeclareDefaultStructors(AppleSMCSensorDispatcher)
public:
    bool publish() {
        setProperty("IOUserClientClass", "AppleSMCSensorDispatcherUserClient");
        registerService();
        return true;
    }
};
OSDefineMetaClassAndStructors(AppleSMCSensorDispatcher, IOService)

class AppleSMCSensorDispatcherUserClient : public IOUserClient {
    OSDeclareDefaultStructors(AppleSMCSensorDispatcherUserClient)
    int32_t pid = 0;

    static IOReturn sCount(OSObject *, void *, IOExternalMethodArguments *args) {
        args->scalarOutput[0] = THERMAL_LEVEL_KEYS;
        IOLockLock(gLock);
        gUse.counts++;
        IOLockUnlock(gLock);
        return kIOReturnSuccess;
    }
    static IOReturn sKeys(OSObject *, void *, IOExternalMethodArguments *args) {
        if (!args->structureOutput) return kIOReturnBadArgument;
        uint32_t keys[THERMAL_LEVEL_SLOTS];
        thermal_level_fill_keys(keys);
        memcpy(args->structureOutput, keys, sizeof keys);
        IOLockLock(gLock);
        gUse.lists++;
        IOLockUnlock(gLock);
        return kIOReturnSuccess;
    }
    static IOReturn sValues(OSObject *target, void *, IOExternalMethodArguments *args) {
        if (!args->structureOutput) return kIOReturnBadArgument;
        uint32_t values[THERMAL_LEVEL_SLOTS];
        IOLockLock(gLock);
        thermal_level_fill_values(values, currentLevel());
        thermal_level_use_read(&gUse, static_cast<AppleSMCSensorDispatcherUserClient *>(target)->pid);
        IOLockUnlock(gLock);
        memcpy(args->structureOutput, values, sizeof values);
        return kIOReturnSuccess;
    }
    static IOReturn sWrite(OSObject *, void *, IOExternalMethodArguments *args) {
        if (!args->structureInput) return kIOReturnBadArgument;
        IOLockLock(gLock);
        const int good = thermal_level_use_write(&gUse, static_cast<const uint8_t *>(args->structureInput));
        IOLockUnlock(gLock);
        return good ? kIOReturnSuccess : kIOReturnBadArgument;
    }

public:
    bool initWithTask(task_t task, void *security, UInt32 type) override {
        OSObject *entitlement = copyClientEntitlement(task, THERMAL_LEVEL_ENTITLEMENT);
        const bool entitled = entitlement == kOSBooleanTrue;
        OSSafeReleaseNULL(entitlement);
        if (!entitled) {
            IOLockLock(gLock);
            gUse.refused++;
            IOLockUnlock(gLock);
            return false;
        }
        if (!IOUserClient::initWithTask(task, security, type)) return false;
        pid = proc_selfpid();
        return true;
    }
    bool start(IOService *provider) override {
        if (!OSDynamicCast(AppleSMCSensorDispatcher, provider) || !IOService::start(provider)) return false;
        setProperty(kIOUserClientDefaultLockingKey, kOSBooleanTrue);
        IOLockLock(gLock);
        gUse.opens++;
        IOLockUnlock(gLock);
        return true;
    }
    IOReturn clientClose() override {
        IOLockLock(gLock);
        gUse.closes++;
        IOLockUnlock(gLock);
        terminate();
        return kIOReturnSuccess;
    }
    IOReturn externalMethod(uint32_t selector, IOExternalMethodArguments *args, IOExternalMethodDispatch *, OSObject *, void *) override {
        static const IOExternalMethodDispatch methods[THERMAL_LEVEL_SELECTORS] = {
            {&AppleSMCSensorDispatcherUserClient::sCount, 0, 0, 1, 0},
            {&AppleSMCSensorDispatcherUserClient::sKeys, 0, 0, 0, THERMAL_LEVEL_ARRAY_BYTES},
            {&AppleSMCSensorDispatcherUserClient::sValues, 0, 0, 0, THERMAL_LEVEL_ARRAY_BYTES},
            {&AppleSMCSensorDispatcherUserClient::sWrite, 0, THERMAL_LEVEL_WRITE_BYTES, 0, 0},
        };
        if (selector >= THERMAL_LEVEL_SELECTORS) {
            IOLockLock(gLock);
            gUse.unsupported++;
            gUse.last_unsupported = selector;
            IOLockUnlock(gLock);
            return kIOReturnUnsupported;
        }
        return IOUserClient::externalMethod(selector, args, const_cast<IOExternalMethodDispatch *>(&methods[selector]), this, nullptr);
    }
};
OSDefineMetaClassAndStructors(AppleSMCSensorDispatcherUserClient, IOUserClient)

extern "C" void sheng_thermal_level_probe(void) {
    unsigned mode = 1;
    PE_parse_boot_argn("thermal-level", &mode, sizeof mode);
    if (mode != 1 || native_thermal_level_state) return;
    thermal_level_init(&gLevel);
    if (native_thermal_info[0] != 1 && native_thermal_info[0] != 2) {
        native_thermal_level_state = -1;
        return;
    }
    nanoseconds_to_absolutetime(kMinIntervalNs, &gMinIntervalAbs);
    gLock = IOLockAlloc();
    if (!gLock) {native_thermal_level_state = -2; return;}
    static const char *const kClassNames[2] = {"AppleSMCSensorDispatcher", "AppleSMCSensorDispatcherUserClient"};
    for (const char *name : kClassNames) {
        const OSSymbol *symbol = OSSymbol::withCString(name);
        const bool taken = symbol && OSMetaClass::getMetaClassWithName(symbol);
        OSSafeReleaseNULL(symbol);
        if (taken) {native_thermal_level_state = -12; return;}
    }
    void *handle = OSMetaClass::preModLoad(g_kernel_kmod_info.name);
    if (!handle) {native_thermal_level_state = -10; return;}
    sheng_thermal_level_static_init();
    if (OSMetaClass::postModLoad(handle)) {native_thermal_level_state = -11; return;}
    IOLockLock(gLock);
    currentLevel();
    IOLockUnlock(gLock);
    AppleSMCSensorDispatcher *service = OSTypeAlloc(AppleSMCSensorDispatcher);
    if (!service || !service->init()) {
        OSSafeReleaseNULL(service);
        native_thermal_level_state = -2;
        return;
    }
    if (!service->attach(IOService::getPlatform())) {
        service->release();
        native_thermal_level_state = -3;
        return;
    }
    if (!service->start(IOService::getPlatform()) || !service->publish()) {
        service->detach(IOService::getPlatform());
        service->release();
        native_thermal_level_state = -3;
        return;
    }
    native_thermal_level_state = 1;
    service->release();
    IOLog("UKE THERMAL LEVEL: AppleSMCSensorDispatcher published (level=%u)\n", (unsigned)gLevel.level);
}

extern "C" unsigned sheng_thermal_level_row(char *row, unsigned size) {
    if (!native_thermal_level_state || !row || size < 2) return 0;
    return thermal_level_row(row, size, native_thermal_level_state, &gLevel, &gUse);
}
