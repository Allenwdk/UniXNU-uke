/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#pragma once

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

enum { UkeMotionAccel, UkeMotionGyro, UkeMotionSensorCount };

void uke_motion_hid_start(void);
void uke_motion_hid_available(unsigned sensor, bool available);
void uke_motion_hid_sample(unsigned sensor, const int64_t xyz_micro_si[3], uint64_t timestamp);
void uke_motion_set_interval(unsigned sensor, uint32_t interval_us);

#ifdef __cplusplus
}
#endif
