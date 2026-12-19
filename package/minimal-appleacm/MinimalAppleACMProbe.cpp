/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * MinimalAppleACMProbe.cpp — Late-registration boot probe for MinimalAppleACM.
 *
 * Mirrors BacklightProbe.cpp: gated behind boot-arg `uke-minimal-acm` (or
 * short alias `acm`):
 *   0 (default) : disabled, zero IORegistry footprint
 *   1           : register as "MinimalAppleACM" (safe isolated local-tool mode)
 *   2           : register as "AppleCredentialManager" (audit-only mode)
 *   3           : register as "AppleCredentialManager" (minimal protocol mode)
 */
#include <IOKit/IOService.h>
#include <libkern/OSKextLib.h>
#include <mach/kmod.h>
#include <pexpert/pexpert.h>

#include "../UkeClassRegistration.h"
#include "MinimalAppleACM.h"

extern kmod_info_t g_kernel_kmod_info;
extern "C" void minimal_appleacm_static_init(void) __asm__("__GLOBAL__sub_I_MinimalAppleACM.cpp");
extern "C" void minimal_appleacm_start(unsigned mode);

extern "C" {
volatile int32_t minimal_appleacm_stats[8] = {0};
}

extern "C" void minimal_appleacm_probe(void) {
    unsigned mode = 0;
    if ((!PE_parse_boot_argn("uke-minimal-acm", &mode, sizeof(mode)) &&
         !PE_parse_boot_argn("acm", &mode, sizeof(mode))) ||
        mode == 0 || minimal_appleacm_stats[0] != 0) {
        return;
    }

    minimal_appleacm_stats[1] = (int32_t)mode;

    void *handle = ukeClassBegin(g_kernel_kmod_info.name);
    if (!handle) {
        minimal_appleacm_stats[0] = -10;
        printf("UKE ACM: ukeClassBegin failed\n");
        return;
    }
    minimal_appleacm_static_init();
    const OSReturn status = ukeClassEnd(handle);
    if (status != kOSReturnSuccess) {
        minimal_appleacm_stats[0] = -11;
        printf("UKE ACM: ukeClassEnd failed (%d)\n", (int)status);
        return;
    }

    minimal_appleacm_start(mode);
}
