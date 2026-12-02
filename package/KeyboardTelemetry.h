// SPDX-License-Identifier: BSD-2-Clause-Patent
// Passive protocol metadata only. Never retain HID payloads or auth material.
#ifndef UKE_KEYBOARD_TELEMETRY_H
#define UKE_KEYBOARD_TELEMETRY_H
#include "Wn8030.h"

struct KeyboardTelemetry {
    static constexpr unsigned capacity = 32;
    struct Vendor {
        uint64_t key;
        uint32_t count, emitted;
    } vendors[capacity];
    uint32_t kinds[14], used, overflow, unknownBoundary;
    uint32_t authRequests, authInit, authChallenge, authReason;
    uint32_t attachState, attachMv, attachUart, attachPpm, attachOcp, attachCount;
    uint32_t resultCommand, resultStatus, resultCount, resultErrors, resultErrorCommand, resultErrorStatus, lastBoundary;
    uint64_t lastInputMs;

    void observe(const Wn8030Frame &f, uint64_t now) {
        if (f.kind > 0 && f.kind < 14) ++kinds[f.kind];
        if (f.kind == Wn8030Keyboard || f.kind == Wn8030Consumer ||
            f.kind == Wn8030Touchpad || f.kind == Wn8030Mouse) {
            lastInputMs = now;
            return;
        }
        const uint8_t *p = f.record;
        if (!p || f.wire_length < 6) return;
        // Only type, route, command and declared size: never p[6..] by default.
        const uint64_t key = uint64_t(p[0]) | uint64_t(p[2]) << 8 | uint64_t(p[3]) << 16 |
                             uint64_t(p[4]) << 24 | uint64_t(p[5]) << 32;
        unsigned i = 0;
        for (; i < used && vendors[i].key != key; ++i) {}
        if (i == capacity) ++overflow;
        else {
            if (i == used) {vendors[i].key = key; ++used;}
            ++vendors[i].count;
        }
        if ((p[2] != 0x38 && p[2] != 0x18) || p[3] != 0x80) return;
        if (f.kind == Wn8030AuthRequest && f.wire_length >= 7) {
            ++authRequests;
            authReason = p[6] == 0 || p[6] == 1 || p[6] == 100 ? p[6] : 255;
        }
        if (f.kind == Wn8030AuthInit) ++authInit;
        if (f.kind == Wn8030AuthChallenge) ++authChallenge;
        // Explicit allowlist of electrical/status fields, excluding identity.
        if (p[4] == 0xa2 && f.wire_length >= 10) {
            attachState = p[9]; ++attachCount;
        }
        if (p[4] == 0xa2 && f.wire_length >= 19) {
            attachMv = p[10] | uint32_t(p[11]) << 8;
            attachUart = p[12] | uint32_t(p[13]) << 8;
            attachPpm = p[14] | uint32_t(p[15]) << 8 | uint32_t(p[16]) << 16 | uint32_t(p[17]) << 24;
            attachOcp = p[18];
        }
        if (p[4] == WN8030_MSG_COMMAND_RESULT && f.wire_length >= 8) {
            resultCommand = p[5]; resultStatus = p[7]; ++resultCount;
            if (p[7]) {++resultErrors; resultErrorCommand = p[5]; resultErrorStatus = p[7];}
        }
    }
};
#endif
