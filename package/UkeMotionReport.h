// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once

#include <stdint.h>

namespace uke_motion {

constexpr int64_t kStandardGravity = 9806650;
constexpr int32_t kReportLimit = 1000000;

// SSC firmware coordinates are already OEM portrait for both IMUs. Android's
// stationary acceleration points up; Core Motion reports the opposite sign.
// Reports carry g (acceleration) and rad/s (gyro), with exponent -4.
constexpr int32_t reportValue(int64_t microSI, bool gyro)
{
    const int64_t divisor = gyro ? 100 : kStandardGravity;
    const int64_t limit = gyro ? kReportLimit * divisor : kReportLimit * divisor / 10000;
    if (microSI > limit) microSI = limit;
    if (microSI < -limit) microSI = -limit;
    int64_t numerator = gyro ? microSI : -microSI * 10000;
    numerator += numerator < 0 ? -divisor / 2 : divisor / 2;
    return static_cast<int32_t>(numerator / divisor);
}

enum class Orientation : uint8_t {
    Unknown, Portrait, PortraitUpsideDown, LandscapeLeft, LandscapeRight,
};

constexpr uint8_t orientationBits(Orientation orientation)
{
    const unsigned index = static_cast<unsigned>(orientation);
    return index >= 1 && index <= 4 ? static_cast<uint8_t>(1u << (index - 1)) : 0;
}

inline Orientation classify(const int64_t xyz[3])
{
    // Full-scale shocks, flat surfaces and near-diagonal positions keep the
    // previous orientation. Bound input before taking magnitudes.
    for (unsigned axis = 0; axis < 3; ++axis)
        if (xyz[axis] > 13000000 || xyz[axis] < -13000000)
            return Orientation::Unknown;
    const int64_t x = xyz[0] < 0 ? -xyz[0] : xyz[0];
    const int64_t y = xyz[1] < 0 ? -xyz[1] : xyz[1];
    const int64_t z = xyz[2] < 0 ? -xyz[2] : xyz[2];
    if (z > 6500000)
        return Orientation::Unknown;
    if (x > 6500000 && x - y > 1700000)
        return xyz[0] > 0 ? Orientation::LandscapeLeft : Orientation::LandscapeRight;
    if (y > 6500000 && y - x > 1700000)
        return xyz[1] > 0 ? Orientation::Portrait : Orientation::PortraitUpsideDown;
    return Orientation::Unknown;
}

struct OrientationFilter {
    Orientation candidate = Orientation::Unknown;
    Orientation committed = Orientation::Unknown;
    uint64_t since = 0;

    Orientation sample(const int64_t xyz[3], uint64_t time, uint64_t settleTicks)
    {
        const Orientation next = classify(xyz);
        if (next != candidate || time < since) {
            candidate = next;
            since = time;
        }
        if (next == Orientation::Unknown || next == committed || time - since < settleTicks)
            return Orientation::Unknown;
        return next;
    }
};

constexpr void put32(uint8_t *dst, uint32_t word)
{
    for (unsigned byte = 0; byte < 4; ++byte)
        dst[byte] = static_cast<uint8_t>(word >> (byte * 8));
}

constexpr uint32_t get32(const uint8_t *src)
{
    return uint32_t(src[0]) | uint32_t(src[1]) << 8 | uint32_t(src[2]) << 16 | uint32_t(src[3]) << 24;
}

}
