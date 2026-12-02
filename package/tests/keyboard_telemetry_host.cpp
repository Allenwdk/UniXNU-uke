// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "../KeyboardTelemetry.h"
#include <cassert>
#include <cstdio>
#include <cstring>

int main() {
    KeyboardTelemetry t{};
    uint8_t frame[WN8030_FRAME_BYTES] = {0x57, 0, 0x39};
    // Packed keyboard, auth request and MCU busy result in one read.
    frame[3] = WN8030_KEYBOARD_ID;
    const uint8_t auth[16] = {0x22, 0, 0x38, 0x80, 0x24, 1, 100};
    const uint8_t busy[16] = {0x22, 0, 0x38, 0x80, 0xf0, 0x25, 1, 3};
    memcpy(frame + 12, auth, 16); memcpy(frame + 28, busy, 16);
    unsigned cursor = 0; Wn8030Frame f;
    while (wn8030_next(frame, &cursor, &f)) t.observe(f, 1234);
    assert(t.lastInputMs == 1234 && t.kinds[Wn8030Keyboard] == 1);
    assert(t.authRequests == 1 && t.authReason == 100);
    assert(t.resultCount == 1 && t.resultCommand == 0x25 && t.resultStatus == 3);
    assert(t.used == 2);
    uint8_t success[16] = {0x22, 0, 0x18, 0x80, 0xf0, 0x21, 1, 0};
    f.kind = Wn8030Other; f.record = success; f.wire_length = 16; t.observe(f, 1500);
    assert(t.resultErrors == 1 && t.resultErrorCommand == 0x25 && t.resultErrorStatus == 3);
    assert(t.resultCount == 2 && t.resultCommand == 0x21 && !t.resultStatus);
    // Auth payload variations are absent from metadata and cannot create rows.
    uint8_t challenge[65] = {0x24, 0, 0x38, 0x80, 0x32, 32};
    f = {}; f.kind = Wn8030AuthChallenge; f.record = challenge; f.wire_length = 65;
    t.observe(f, 2000); auto before = t;
    memset(challenge + 6, 0xa7, sizeof(challenge) - 6); t.observe(f, 3000);
    assert(t.used == before.used && t.authChallenge == before.authChallenge + 1);
    assert(t.vendors[3].key == before.vendors[3].key && t.lastInputMs == 1234);
    // MCU electrical faults are retained for long attach reports.
    uint8_t attach[32] = {0x23, 0, 0x38, 0x80, 0xa2, 19};
    attach[9] = 0x43; attach[10] = 0x34; attach[11] = 0x12;
    attach[12] = 7; attach[14] = 9; attach[18] = 1;
    f.kind = Wn8030Attach; f.record = attach; f.wire_length = 32; t.observe(f, 4000);
    assert(t.attachCount == 1 && t.attachState == 0x43 && t.attachMv == 0x1234);
    assert(t.attachUart == 7 && t.attachPpm == 9 && t.attachOcp == 1);
    // Identity contains the full route; table capacity and short records are bounded.
    KeyboardTelemetry bounded{}; f.kind = Wn8030Other;
    for (unsigned i = 0; i < 1000; ++i) {
        attach[3] = i >> 8; attach[4] = i; bounded.observe(f, i);
    }
    assert(bounded.used == KeyboardTelemetry::capacity && bounded.overflow == 968);
    f.wire_length = 5; before = bounded; bounded.observe(f, 0);
    assert(bounded.used == before.used && bounded.overflow == before.overflow);
    puts("PASS packed protocol metadata, auth payload exclusion, MCU faults, full routes and bounded table");
}
