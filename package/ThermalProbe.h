/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* SM7675 (cliffs / uke) TSENS v2 temperature sensors, adapted from UniXNU-sheng ThermalProbe.h.
 *
 * Register bases and sensor-to-zone mapping come directly from work/ref-vendor-dt/qcom/cliffs-thermal.dtsi:
 *   tsens0: TM 0x0c228000, SROT 0x0c222000 (14 sensors: aoss-0, cpuss-0..1, cpu-1-0..3 [A720 D1], cpu-2-0-0..2 [X4 D2])
 *   tsens1: TM 0x0c229000, SROT 0x0c223000 (16 sensors: aoss-1, cpu-0-0..2 [A520 D0], nsp*4, gpuss-0..3, video, ddr, cam*2)
 *   tsens2: TM 0x0c22a000, SROT 0x0c224000 (5 sensors: aoss-2, mdmss-0..3)
 * Each TM window carries 32-bit status words at 0xa0 + 4 * sensor (12-bit signed tenths of a degree in bits 11:0,
 * valid in bit 21, threshold flags in 20:16); SROT 0x4 is the control word (bit 0 enable, bits 18:3 per-sensor enable). */
#ifndef SHENG_THERMAL_PROBE_H
#define SHENG_THERMAL_PROBE_H
#include <stdint.h>
#include <stdarg.h>
#ifdef KERNEL
#include <libkern/libkern.h>
#else
#include <stdio.h>
#endif

enum {
    THERMAL_CONTROLLERS = 3, THERMAL_SENSORS = 16,
    THERMAL_TM_STATUS = 0xa0,                       /* + 4 * sensor */
    THERMAL_STATUS_TEMP_MASK = 0xfff, THERMAL_STATUS_VALID = 1u << 21,
    THERMAL_STATUS_FLAGS_SHIFT = 16, THERMAL_STATUS_FLAGS_MASK = 0x1f,   /* min, lower, upper, critical, max */
    THERMAL_SROT_VERSION = 0x0, THERMAL_SROT_CTRL = 0x4,
    THERMAL_CTRL_ENABLE = 1u << 0, THERMAL_CTRL_SENSOR_SHIFT = 3,
    THERMAL_WINDOW = 0x1000,
    THERMAL_READ_TRIES = 3,
    THERMAL_NONE = INT32_MIN                        /* no reading: sensor disabled, or no stable value */
};
/* SM7675 (cliffs) TM and SROT bases of the three TSENS v2 controllers. */
static const uint64_t thermal_tm_base[THERMAL_CONTROLLERS] = {0x0c228000, 0x0c229000, 0x0c22a000};
static const uint64_t thermal_srot_base[THERMAL_CONTROLLERS] = {0x0c222000, 0x0c223000, 0x0c224000};
static const unsigned thermal_sensor_count[THERMAL_CONTROLLERS] = {14, 16, 5};

/* The groups a row reports: the hottest sensor of each. The first three are the CPU frequency domains in order. */
enum {
    THERMAL_GROUP_CPU_D0, THERMAL_GROUP_CPU_D1, THERMAL_GROUP_CPU_D2, THERMAL_GROUP_CPUSS, THERMAL_GROUP_GPU, THERMAL_GROUP_MODEM,
    THERMAL_GROUP_OTHER, THERMAL_GROUP_UNNAMED, THERMAL_GROUPS
};
static const char *const thermal_group_name[THERMAL_GROUPS] = {"cpu0-2", "cpu3-6", "cpu7", "cpuss", "gpu", "modem", "other", "unnamed"};

/* SM7675 (cliffs-thermal.dtsi) sensor -> group table. */
#define TG(x) THERMAL_GROUP_##x
static const uint8_t thermal_group_of[THERMAL_CONTROLLERS][THERMAL_SENSORS] = {
    /* tsens0: aoss-0, cpuss-0..1, cpu-1-0..3 (8 sensors = A720 D1), cpu-2-0-0..2 (3 sensors = X4 D2), 2 unused */
    {TG(OTHER), TG(CPUSS), TG(CPUSS),
     TG(CPU_D1), TG(CPU_D1), TG(CPU_D1), TG(CPU_D1), TG(CPU_D1), TG(CPU_D1), TG(CPU_D1), TG(CPU_D1),
     TG(CPU_D2), TG(CPU_D2), TG(CPU_D2), TG(UNNAMED), TG(UNNAMED)},
    /* tsens1: aoss-1, cpu-0-0..2 (A520 D0), nsp*4, gpuss-0..3, video, ddr, camera-0..1 */
    {TG(OTHER), TG(CPU_D0), TG(CPU_D0), TG(CPU_D0),
     TG(OTHER), TG(OTHER), TG(OTHER), TG(OTHER),
     TG(GPU), TG(GPU), TG(GPU), TG(GPU),
     TG(OTHER), TG(OTHER), TG(OTHER), TG(OTHER)},
    /* tsens2: aoss-2, mdmss-0..3, 11 unused */
    {TG(OTHER), TG(MODEM), TG(MODEM), TG(MODEM), TG(MODEM),
     TG(UNNAMED), TG(UNNAMED), TG(UNNAMED), TG(UNNAMED), TG(UNNAMED), TG(UNNAMED),
     TG(UNNAMED), TG(UNNAMED), TG(UNNAMED), TG(UNNAMED), TG(UNNAMED)},
};
#undef TG

/* Millidegrees Celsius of a status word's temperature field. */
static inline int32_t thermal_status_mc(uint32_t status)
{
    const uint32_t field = status & THERMAL_STATUS_TEMP_MASK;
    const int32_t tenths = (field & 0x800) ? (int32_t)field - 0x1000 : (int32_t)field;
    return tenths * 100;
}

static inline int thermal_pick(const uint32_t *status, unsigned reads, int32_t *mc)
{
    for (unsigned i = 0; i < reads; ++i)
        if (status[i] & THERMAL_STATUS_VALID) {*mc = thermal_status_mc(status[i]); return 1;}
    for (unsigned i = 1; i < reads; ++i)
        if ((status[i] & THERMAL_STATUS_TEMP_MASK) == (status[i - 1] & THERMAL_STATUS_TEMP_MASK)) {*mc = thermal_status_mc(status[i]); return 1;}
    return 0;
}

static inline int thermal_sensor_enabled(uint32_t ctrl, unsigned sensor)
{
    return (ctrl & THERMAL_CTRL_ENABLE) && ((ctrl >> (THERMAL_CTRL_SENSOR_SHIFT + sensor)) & 1u);
}

static inline void thermal_groups(const int32_t mc[THERMAL_CONTROLLERS][THERMAL_SENSORS], int32_t out[THERMAL_GROUPS])
{
    for (unsigned g = 0; g < THERMAL_GROUPS; ++g) out[g] = THERMAL_NONE;
    for (unsigned c = 0; c < THERMAL_CONTROLLERS; ++c)
        for (unsigned s = 0; s < thermal_sensor_count[c]; ++s) {
            const uint8_t g = thermal_group_of[c][s];
            if (mc[c][s] != THERMAL_NONE && (out[g] == THERMAL_NONE || mc[c][s] > out[g])) out[g] = mc[c][s];
        }
}

static inline uint32_t thermal_lut_khz(uint32_t row) {return (row >> 30) ? 19200u * (row & 0xffu) : 300000u;}

struct thermal_limit {
    uint32_t busy, limited, lowest_khz;
    int32_t limited_min, limited_max;
    int64_t limited_sum, free_sum;
    int32_t free_max;
};

static inline void thermal_limit_init(struct thermal_limit *l)
{
    l->busy = l->limited = l->lowest_khz = 0;
    l->limited_sum = l->free_sum = 0;
    l->limited_min = l->limited_max = l->free_max = THERMAL_NONE;
}

static inline int thermal_limit_add(struct thermal_limit *l, unsigned busy_pm, uint32_t running_khz, uint32_t voted_khz, int32_t mc)
{
    if (busy_pm < 900 || !voted_khz || !running_khz || mc == THERMAL_NONE) return 0;
    l->busy++;
    if (running_khz * 5 >= voted_khz * 4) {
        l->free_sum += mc;
        if (l->free_max == THERMAL_NONE || mc > l->free_max) l->free_max = mc;
        return 0;
    }
    l->limited++;
    l->limited_sum += mc;
    if (l->limited_min == THERMAL_NONE || mc < l->limited_min) l->limited_min = mc;
    if (l->limited_max == THERMAL_NONE || mc > l->limited_max) l->limited_max = mc;
    if (!l->lowest_khz || running_khz < l->lowest_khz) l->lowest_khz = running_khz;
    return 1;
}

static inline int32_t thermal_limit_limited_mean(const struct thermal_limit *l)
{
    return l->limited ? (int32_t)(l->limited_sum / (int64_t)l->limited) : THERMAL_NONE;
}
static inline int32_t thermal_limit_free_mean(const struct thermal_limit *l)
{
    return l->busy > l->limited ? (int32_t)(l->free_sum / (int64_t)(l->busy - l->limited)) : THERMAL_NONE;
}

static inline unsigned thermal_put(char *row, unsigned n, unsigned size, const char *fmt, ...)
{
    if (n + 1 >= size) return n;
    va_list ap;
    va_start(ap, fmt);
    const int wrote = vsnprintf(row + n, size - n, fmt, ap);
    va_end(ap);
    if (wrote <= 0) return n;
    return n + (unsigned)wrote < size ? n + (unsigned)wrote : size - 1;
}

static inline unsigned thermal_put_degrees(char *row, unsigned n, unsigned size, int32_t mc)
{
    if (mc == THERMAL_NONE) return thermal_put(row, n, size, "-");
    const unsigned a = (unsigned)(mc < 0 ? -(int64_t)mc : mc);
    return thermal_put(row, n, size, "%s%u.%u", mc < 0 ? "-" : "", a / 1000, a % 1000 / 100);
}

static inline unsigned thermal_row_groups(char *row, unsigned size, uint32_t samples, const int32_t now[THERMAL_GROUPS],
                                          const int32_t peak[THERMAL_GROUPS])
{
    unsigned n = thermal_put(row, 0, size, "[thermal] n=%u", samples);
    for (unsigned g = 0; g < THERMAL_GROUPS; ++g) {
        if (now[g] == THERMAL_NONE && peak[g] == THERMAL_NONE) continue;
        n = thermal_put(row, n, size, " %s=", thermal_group_name[g]);
        n = thermal_put_degrees(row, n, size, now[g]);
        n = thermal_put(row, n, size, "/");
        n = thermal_put_degrees(row, n, size, peak[g]);
    }
    return n;
}
#endif
