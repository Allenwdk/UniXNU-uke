// SPDX-License-Identifier: BSD-2-Clause-Patent
#ifndef UKE_KEYBOARD_AUTH_H
#define UKE_KEYBOARD_AUTH_H
#include "Wn8030.h"
#include <string.h>

struct KeyboardAuth {
    enum Phase {Idle, Init, Challenge, Crypto, Confirm, Complete, Failed};
    Phase phase = Idle;
    uint32_t generation = 0, attempts = 0, error = 0;
    uint64_t due = 0;
    uint8_t uid[16] = {}, meta[4] = {}, challenge[16] = {}, request[20] = {};

    void reset() {
        ++generation; phase = Idle; attempts = error = 0; due = 0;
        memset(uid, 0, sizeof uid); memset(meta, 0, sizeof meta);
        memset(challenge, 0, sizeof challenge); memset(request, 0, sizeof request);
    }
    static bool valid(const Wn8030Frame &f, uint8_t cmd, unsigned payload) {
        const uint8_t *p = f.record;
        if (!p || f.wire_length < payload + 7 || p[2] != 0x38 || p[3] != 0x80 ||
            p[4] != cmd || p[5] != payload) return false;
        uint8_t sum = 0;
        for (unsigned i = 0; i < payload + 6; ++i) sum += p[i];
        return sum == p[payload + 6];
    }
    template<class IO> void fail(IO &io, unsigned why) {
        error = why; phase = Failed; due = io.now() + 5000;
        io.status(phase, error);
    }
    template<class IO> void begin(IO &io) {
        if (!io.attached()) return;
        reset(); attempts = 1; phase = Init; due = io.now() + 5000;
        static const uint8_t magic[] = {'M','I','A','U','T','H'};
        if (!io.send(0x31, magic, sizeof magic)) fail(io, 1);
        else io.status(phase, 0);
    }
    template<class IO> void report(IO &io, const Wn8030Frame &f) {
        if (!io.attached() || !f.record || f.wire_length < 7) return;
        const uint8_t *p = f.record;
        if (p[4] == 0x24 && valid(f, 0x24, 1)) {
            if (phase == Idle || phase == Complete || phase == Failed) begin(io);
            return;
        }
        if (phase == Init && valid(f, 0x31, 26)) {
            const uint8_t *a = p + 24, *b = p + 28;
            // Xiaomi's official offline key, as selected by MiDevAuthService.
            const uint8_t *offline = !(a[0] & 0x40) && a[3] == 2 ? a :
                                     !(b[0] & 0x40) && b[3] == 2 ? b : nullptr;
            if (!offline) {fail(io, 2); return;}
            memcpy(uid, p + 8, 16); memcpy(meta, offline, 4);
            if (!io.random(challenge, 16)) {fail(io, 3); return;}
            memcpy(request, meta, 4); memcpy(request + 4, challenge, 16);
            phase = Challenge; due = io.now() + 5000;
            if (!io.send(0x32, request, 20)) fail(io, 4);
            else io.status(phase, 0);
        } else if (phase == Challenge && (valid(f, 0x32, 32) || valid(f, 0x32, 16))) {
            // Verification always uses the real TA, including older one-way covers.
            const bool mutual = p[5] == 32;
            if (!io.submit(generation, uid, meta, challenge, p + 6, mutual ? p + 22 : nullptr)) {
                fail(io, 5); return;
            }
            phase = Crypto; due = io.now() + 15000; io.status(phase, 0);
        }
    }
    template<class IO> void step(IO &io) {
        if (!io.attached()) return;
        if (phase == Idle) {begin(io); return;}
        if (phase == Crypto) {
            uint8_t token[16] = {}; bool mutual = false;
            const int result = io.result(generation, token, &mutual);
            if (result < 0) fail(io, unsigned(-result));
            else if (result > 0) {
                if (!mutual) {phase = Complete; due = 0; io.status(phase, 0);}
                else {
                    phase = Confirm;
                    if (!io.send(0x33, token, 16)) fail(io, 7);
                    else {
                        // Stock sends step 5 without waiting for a response.
                        // TA verification and token generation must both pass.
                        phase = Complete; due = 0; io.status(phase, 0);
                    }
                }
            }
            memset(token, 0, sizeof token);
        }
        if (due && io.now() >= due && phase != Failed) fail(io, 8);
        if (phase == Failed && io.now() >= due && attempts < 3) {
            const uint32_t retry = attempts + 1;
            begin(io); attempts = retry;
        }
    }
};
#endif
