// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "../UkeMotionReport.h"

#include <cassert>

using namespace uke_motion;

int main()
{
    assert(reportValue(kStandardGravity, false) == -10000);
    assert(reportValue(-kStandardGravity, false) == 10000);
    assert(reportValue(0, false) == 0);
    assert(reportValue(1570796, true) == 15708);
    assert(reportValue(-1570796, true) == -15708);
    assert(reportValue(INT64_MAX, true) == kReportLimit);
    assert(reportValue(INT64_MIN, false) == kReportLimit);

    uint8_t report[5] = {2};
    put32(report + 1, 10000);
    assert(report[1] == 0x10 && report[2] == 0x27 && report[3] == 0 && report[4] == 0);
    assert(get32(report + 1) == 10000);

    constexpr int64_t portrait[3] = {0, kStandardGravity, 0};
    constexpr int64_t inverted[3] = {0, -kStandardGravity, 0};
    constexpr int64_t left[3] = {kStandardGravity, 0, 0};
    constexpr int64_t right[3] = {-kStandardGravity, 0, 0};
    constexpr int64_t flat[3] = {0, 0, kStandardGravity};
    constexpr int64_t diagonal[3] = {6900000, 7000000, 0};
    constexpr int64_t shock[3] = {INT64_MIN, 0, 0};
    assert(classify(portrait) == Orientation::Portrait);
    assert(classify(inverted) == Orientation::PortraitUpsideDown);
    assert(classify(left) == Orientation::LandscapeLeft);
    assert(classify(right) == Orientation::LandscapeRight);
    assert(classify(flat) == Orientation::Unknown);
    assert(classify(diagonal) == Orientation::Unknown);
    assert(classify(shock) == Orientation::Unknown);
    assert(orientationBits(Orientation::Unknown) == 0);
    assert(orientationBits(Orientation::Portrait) == 1);
    assert(orientationBits(Orientation::PortraitUpsideDown) == 2);
    assert(orientationBits(Orientation::LandscapeLeft) == 4);
    assert(orientationBits(Orientation::LandscapeRight) == 8);

    OrientationFilter filter;
    assert(filter.sample(portrait, 10, 5) == Orientation::Unknown);
    assert(filter.sample(right, 13, 5) == Orientation::Unknown);
    assert(filter.sample(diagonal, 15, 5) == Orientation::Unknown);
    assert(filter.sample(right, 16, 5) == Orientation::Unknown);
    assert(filter.sample(right, 20, 5) == Orientation::Unknown);
    assert(filter.sample(right, 21, 5) == Orientation::LandscapeRight);
    filter.committed = Orientation::LandscapeRight;
    assert(filter.sample(flat, 30, 5) == Orientation::Unknown);
    assert(filter.sample(right, 40, 5) == Orientation::Unknown);
    assert(filter.sample(right, 45, 5) == Orientation::Unknown);
    assert(filter.sample(left, 46, 5) == Orientation::Unknown);
    assert(filter.sample(left, 51, 5) == Orientation::LandscapeLeft);
}
