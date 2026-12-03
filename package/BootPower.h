// SPDX-License-Identifier: MIT
#ifndef UKE_BOOT_POWER_H
#define UKE_BOOT_POWER_H
#include <stdint.h>

enum { BootPowerOff = 0x84000008u, BootPowerReset = 0x84000009u };

// Preserve Uke's panic screen, including XNU's fallback through kPERestartCPU.
static inline int boot_power_dispatch(unsigned type, int in_panic, int off_available, int reset_available,
                                      int (*invoke)(uint32_t)) {
  switch (type) {
    case kPEHaltCPU:
    case kPEUPSDelayHaltCPU:
      return !in_panic && off_available ? invoke(BootPowerOff) : -1;
    case kPERestartCPU:
    case kPEPanicRestartCPU:
    case kPEPanicRestartCPUNoCallouts:
      return !in_panic && reset_available ? invoke(BootPowerReset) : -1;
    case kPEPanicSync:
    case kPEPagingOff:
    case kPEPanicBegin:
    case kPEPanicEnd:
    case kPEPanicDiagnosticsDone:
    case kPEPanicDiagnosticsInProgress:
      return 0;
    default:
      return -1;
  }
}
#endif
