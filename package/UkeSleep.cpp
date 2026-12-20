// SPDX-License-Identifier: BSD-2-Clause-Patent
// ArmCpu board adaptation combining UniXNU-sheng deep sleep & subsystem quiescing
// with macOS-ForUke's Uke PMIC PON, backlight, power button, and WCN6750 Wi-Fi hooks.
#include <IOKit/IOLib.h>
#include <IOKit/IOMessage.h>
#include <IOKit/IOService.h>
#include <IOKit/pwr_mgt/IOPMPrivate.h>
#include <IOKit/pwr_mgt/RootDomain.h>
#include <kern/thread.h>
#include <pexpert/pexpert.h>
#include "ArmCpuSleep.h"

extern "C" int armcpu_sleep_register(const struct armcpu_sleep_board *);
extern "C" int armcpu_sleep_register_poll(const struct armcpu_sleep_poll *);
extern "C" int armcpu_sleep_register_deep(int (*)(void), void (*)(void));
extern "C" volatile struct armcpu_sleep_stats armcpu_sleep_stats;
extern "C" volatile uint32_t armcpu_sleep_deep[8];
extern "C" volatile int32_t uke_gunyah_wdt_sleep[3];
extern "C" uint32_t uke_buttons_sleep_intid(void);
extern "C" bool uke_buttons_sleep_armed(void);
extern "C" bool uke_buttons_sleep_check(void);
extern "C" void uke_buttons_resume(void);
extern "C" void uke_gunyah_wdt_sleep_tick(void);
extern "C" int uke_gunyah_wdt_sleep_suspend(void);
extern "C" void uke_gunyah_wdt_sleep_resume(void);
extern "C" void uke_sleep_backlight(unsigned message);
extern "C" void uke_backlight_power_blank(void);
extern "C" void uke_backlight_power_unblank(void);
extern "C" void uke_backlight_lid(bool closed);
extern "C" void uke_sleep_keyboard(unsigned message) __attribute__((weak_import));
extern "C" bool uke_keyboard_lid_closed(void) __attribute__((weak_import));
extern "C" bool uke_keyboard_lid_opened(void) __attribute__((weak_import));
extern "C" void uke_wifi_ahb_wake(void);
extern "C" void uke_wifi_sleep_resume(void);
extern "C" void uke_wifi_wpss_resume(void);
extern "C" void uke_wifi_net_sleep(void);
extern "C" void uke_wifi_net_resume(void);
extern "C" void sheng_gpu_sleep_quiesce(void);
extern "C" void sheng_cpufreq_sleep_quiesce(void);
extern "C" void sheng_bt_sleep_quiesce(void);
extern "C" void sheng_bt_sleep_resume(void);

extern "C" { volatile uint32_t sheng_system_sleeping; }

namespace {
bool gStarted, gRegistered;
bool gPowerWake, gLidWake, gSleepActive, gPowerSleepRequested, gPowerCancelWake;
uint32_t gWakeIntid;
constexpr uint32_t kLidPollMs = 200;

// These three ArmCpu callbacks execute without normal driver scheduling.
void prepare() {
    __atomic_store_n(&gPowerWake, false, __ATOMIC_RELAXED);
    __atomic_store_n(&gLidWake, false, __ATOMIC_RELAXED);
}

int shouldWake(uint32_t intid) {
    if (intid != gWakeIntid || !uke_buttons_sleep_check()) return 0;
    __atomic_store_n(&gPowerWake, true, __ATOMIC_RELEASE);
    return 1;
}

uint32_t lidPollInterval() {
    if (__atomic_load_n(&gPowerCancelWake, __ATOMIC_ACQUIRE)) return 10;
    return uke_keyboard_lid_closed && uke_keyboard_lid_closed() ? kLidPollMs : 0;
}

int checkLid() {
    if (__atomic_exchange_n(&gPowerCancelWake, false, __ATOMIC_ACQ_REL)) {
        __atomic_store_n(&gPowerWake, true, __ATOMIC_RELEASE);
        return 1;
    }
    if (!uke_keyboard_lid_opened || !uke_keyboard_lid_opened()) return 0;
    __atomic_store_n(&gLidWake, true, __ATOMIC_RELEASE);
    return 1;
}

const struct armcpu_sleep_poll kLidPoll = {lidPollInterval, checkLid};
const struct armcpu_sleep_board kBoard = {
    prepare, shouldWake, nullptr, &gWakeIntid, 1, uke_gunyah_wdt_sleep_tick, 10
};
static_assert(sizeof(kBoard) == ARMCPU_SLEEP_BOARD_SIZE);
static_assert(sizeof(armcpu_sleep_stats) == ARMCPU_SLEEP_STATS_SIZE);

// ArmCpu's deep wait (platform-sleep-psci=0x41000044, verified in SM7675 Cliffs DT):
// disable Gunyah watchdog while boot core loses power; if Gunyah refuses, ArmCpu
// safely stays in WFI and records tick_refused + wdt_rc.
int tickSuspend() { return uke_gunyah_wdt_sleep_suspend(); }
void tickResume() { uke_gunyah_wdt_sleep_resume(); }

IOReturn capabilityChange(void *, void *, UInt32 message, IOService *, void *messageArgument, vm_size_t) {
    if (message != kIOMessageSystemCapabilityChange || !messageArgument) return kIOReturnSuccess;
    auto *p = static_cast<IOPMSystemCapabilityChangeParameters *>(messageArgument);
    const bool fromCpu = (p->fromCapabilities & kIOPMSystemCapabilityCPU) != 0;
    const bool toCpu = (p->toCapabilities & kIOPMSystemCapabilityCPU) != 0;
    if ((p->changeFlags & kIOPMSystemCapabilityWillChange) && fromCpu && !toCpu) {
        IOLog("UKE SLEEP: cap %x->%x stopping Wi-Fi radio for deep sleep\n",
              p->fromCapabilities, p->toCapabilities);
        uke_wifi_net_sleep();
    }
    return kIOReturnSuccess;
}

IOReturn sleepWake(void *, void *, UInt32 message, IOService *, void *, vm_size_t) {
    if (uke_sleep_keyboard) uke_sleep_keyboard(message);
    switch (message) {
    case kIOMessageSystemWillSleep:
        __atomic_store_n(&gSleepActive, true, __ATOMIC_RELEASE);
        __atomic_store_n(&gPowerSleepRequested, false, __ATOMIC_RELEASE);
        __atomic_store_n(&sheng_system_sleeping, 1u, __ATOMIC_RELEASE);
        sheng_bt_sleep_quiesce();
        sheng_gpu_sleep_quiesce();
        sheng_cpufreq_sleep_quiesce();
        IOLog("UKE SLEEP: will sleep power_key_armed=%u lid_poll_ms=%u\n", uke_buttons_sleep_armed(), lidPollInterval());
        uke_sleep_backlight(message);
        break;
    case kIOMessageSystemWillNotSleep:
        __atomic_store_n(&gSleepActive, false, __ATOMIC_RELEASE);
        __atomic_store_n(&gPowerSleepRequested, false, __ATOMIC_RELEASE);
        __atomic_store_n(&gPowerCancelWake, false, __ATOMIC_RELEASE);
        __atomic_store_n(&sheng_system_sleeping, 0u, __ATOMIC_RELEASE);
        sheng_bt_sleep_resume();
        uke_sleep_backlight(message);
        uke_wifi_net_resume();
        break;
    case kIOMessageSystemWillPowerOn: {
        IOPMrootDomain *root = IOService::getPMRootDomain();
        if (root && __atomic_load_n(&gPowerWake, __ATOMIC_ACQUIRE)) {
            root->requestUserActive(root, "Uke power key");
            root->claimSystemWakeEvent(root, kIOPMWakeEventSource, "Uke power key");
        }
        if (__atomic_load_n(&gLidWake, __ATOMIC_ACQUIRE)) {
            uke_backlight_lid(false);
            if (root) {
                root->receivePowerNotification(kIOPMClamshellOpened);
                root->requestUserActive(root, "Uke cover opened");
                root->claimSystemWakeEvent(root, kIOPMWakeEventSource, "Uke cover opened");
            }
        }
        uke_sleep_backlight(message);
        break;
    }
    case kIOMessageSystemHasPoweredOn: {
        __atomic_store_n(&gSleepActive, false, __ATOMIC_RELEASE);
        __atomic_store_n(&gPowerSleepRequested, false, __ATOMIC_RELEASE);
        __atomic_store_n(&gPowerCancelWake, false, __ATOMIC_RELEASE);
        const auto &stats = armcpu_sleep_stats;
        uint64_t rate;
        __asm__ volatile("mrs %0, cntfrq_el0" : "=r"(rate));
        const uint64_t durationMs = rate ? stats.asleep_ticks * 1000 / rate : 0;
        const bool powerWake = __atomic_exchange_n(&gPowerWake, false, __ATOMIC_ACQ_REL);
        const bool lidWake = __atomic_exchange_n(&gLidWake, false, __ATOMIC_ACQ_REL);
        IOLog("UKE SLEEP: resumed power=%u lid=%u reason=%u intid=%u ms=%llu entries=%u ticks=%u spurious=%u masked=%u unarmed=%u cpu_off_failures=%u phase=%u\n",
              powerWake, lidWake, stats.last_reason, stats.last_intid,
              durationMs, stats.entries, stats.ticks, stats.spurious, stats.masked, stats.unarmed,
              stats.cpu_off_failures, stats.phase);
        IOLog("UKE SLEEP PSCI: state=0x%x att=%u pd=%u inl=%u err=%u rc=%d tick_refused=%u src=%u wdt_off=%d wdt_on=%d wdt_rc=%d\n",
              armcpu_sleep_deep[0], armcpu_sleep_deep[1], armcpu_sleep_deep[2], armcpu_sleep_deep[3],
              armcpu_sleep_deep[4], (int32_t)armcpu_sleep_deep[5], armcpu_sleep_deep[6], armcpu_sleep_deep[7],
              uke_gunyah_wdt_sleep[0], uke_gunyah_wdt_sleep[1], uke_gunyah_wdt_sleep[2]);
        uke_sleep_backlight(message);
        if (IOPMrootDomain *root = IOService::getPMRootDomain()) {
            if (powerWake) root->requestUserActive(root, "Uke power key");
            else if (lidWake) root->requestUserActive(root, "Uke cover opened");
            else if (stats.last_reason == ArmcpuWakePowerdown || stats.last_reason == ArmcpuWakeSource)
                root->requestUserActive(root, "Uke sleep wake");
        }
        if (powerWake) uke_buttons_resume();
        __atomic_store_n(&sheng_system_sleeping, 0u, __ATOMIC_RELEASE);
        sheng_bt_sleep_resume();
        uke_wifi_sleep_resume();
        uke_wifi_wpss_resume();
        uke_wifi_ahb_wake();
        uke_wifi_net_resume();
        break;
    }
    default:
        break;
    }
    return kIOReturnSuccess;
}

void install(void *, wait_result_t) {
    thread_set_thread_name(current_thread(), "uke sleep");
    IONotifier *interest = nullptr;
    IONotifier *priorityInterest = nullptr;
    int result = kIOReturnNotReady;
    for (unsigned attempt = 0; attempt < 240; ++attempt) {
        if (uke_buttons_sleep_armed() && IOService::getPMRootDomain()) {
            if (!interest) interest = registerSleepWakeInterest(sleepWake, nullptr, nullptr);
            if (!priorityInterest) priorityInterest = registerPrioritySleepWakeInterest(capabilityChange, nullptr, nullptr);
            if (interest && priorityInterest) {
                result = armcpu_sleep_register(&kBoard);
                if (!result) {
                    const int pollResult = armcpu_sleep_register_poll(&kLidPoll);
                    const int deepResult = armcpu_sleep_register_deep(tickSuspend, tickResume);
                    __atomic_store_n(&gRegistered, true, __ATOMIC_RELEASE);
                    IOLog("UKE SLEEP: wake source ready power_intid=%u lid_poll_rc=%d deep_rc=%d psci_state=0x%x\n",
                          gWakeIntid, pollResult, deepResult, armcpu_sleep_deep[0]);
                    return;
                }
            }
        }
        IOSleep(250);
    }
    if (priorityInterest) priorityInterest->remove();
    if (interest) interest->remove();
    IOLog("UKE SLEEP: wake source unavailable rc=0x%x power_key_armed=%u\n",
          result, uke_buttons_sleep_armed());
}
} // namespace

extern "C" bool uke_platform_sleep_ready(void) {
    return __atomic_load_n(&gRegistered, __ATOMIC_ACQUIRE) && uke_buttons_sleep_armed();
}

extern "C" bool uke_sleep_power_is_blanked(void) {
    return __atomic_load_n(&gPowerSleepRequested, __ATOMIC_ACQUIRE) ||
           __atomic_load_n(&gSleepActive, __ATOMIC_ACQUIRE);
}

extern "C" void uke_sleep_cancel_power_button(void) {
    __atomic_store_n(&gPowerSleepRequested, false, __ATOMIC_RELEASE);
    __atomic_store_n(&gPowerCancelWake, true, __ATOMIC_RELEASE);
    uke_backlight_power_unblank();
    if (IOPMrootDomain *root = IOService::getPMRootDomain()) {
        root->requestUserActive(root, "Uke power key");
        root->claimSystemWakeEvent(root, kIOPMWakeEventSource, "Uke power key");
    }
    IOLog("UKE SLEEP: power button cancel/wake requested\n");
}

extern "C" void uke_sleep_request_power_button(void) {
    if (!uke_platform_sleep_ready()) return;
    if (__atomic_load_n(&gSleepActive, __ATOMIC_ACQUIRE)) return;
    if (__atomic_exchange_n(&gPowerSleepRequested, true, __ATOMIC_ACQ_REL)) return;
    __atomic_store_n(&gPowerCancelWake, false, __ATOMIC_RELEASE);
    uke_backlight_power_blank();
    if (IOPMrootDomain *root = IOService::getPMRootDomain()) {
        const IOReturn rc = root->receivePowerNotification(kIOPMSleepNow);
        IOLog("UKE SLEEP: power button sleep requested rc=0x%x\n", (unsigned)rc);
        if (rc != kIOReturnSuccess) {
            __atomic_store_n(&gPowerSleepRequested, false, __ATOMIC_RELEASE);
            uke_sleep_backlight(kIOMessageSystemWillNotSleep);
        }
    } else {
        __atomic_store_n(&gPowerSleepRequested, false, __ATOMIC_RELEASE);
    }
}

extern "C" void uke_sleep_probe(void) {
    unsigned enabled = 0;
    if (!PE_parse_boot_argn("platform-sleep", &enabled, sizeof(enabled)) || enabled != 1 ||
        __atomic_exchange_n(&gStarted, true, __ATOMIC_ACQ_REL)) return;
    gWakeIntid = uke_buttons_sleep_intid();
    thread_t thread;
    const kern_return_t result = kernel_thread_start(install, nullptr, &thread);
    if (result == KERN_SUCCESS) thread_deallocate(thread);
    else IOLog("UKE SLEEP: registration thread failed rc=0x%x\n", result);
}
