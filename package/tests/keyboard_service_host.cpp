// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "../KeyboardService.h"
#include <cassert>
#include <cstdio>

struct Board {
    uint64_t time = 1;
    uint32_t edges = 0, readCalls = 0, outputCalls = 0, powerCalls = 0, released = 0, resetCalls = 0;
    bool reads = true, outputs = true;
    bool attached() const { return true; }
    uint64_t now() const { return time; }
    uint32_t irqs() const { return edges; }
    bool read() { ++readCalls; return reads; }
    bool apply() { ++outputCalls; return outputs; }
    void power() { ++powerCalls; }
    void consumed(uint32_t) {}
    void release() { ++released; }
    bool recover() { ++resetCalls; return true; }
};

int main() {
    KeyboardService service;
    Board board;
    service.powerDue = KeyboardService::followupPowerMs;
    service.pollDue = board.now();
    service.statePending = true;
    board.reads = board.outputs = false;

    // Both an idle FIFO and a failing backlight command can keep refusing
    // traffic. Neither path is allowed to reset an otherwise working keyboard.
    for (unsigned n = 0; n < 8; ++n) {
        service.step(board);
        assert(!service.recovering && !service.readFailures && !board.released);
        board.time += KeyboardService::pollMs;
    }
    assert(board.powerCalls == 1 && board.readCalls == 8 && board.outputCalls == 8);

    service.step(board);
    const unsigned writes = board.outputCalls;
    board.reads = true;
    ++board.edges;
    ++board.time;
    service.step(board);
    assert(service.seen == board.edges && board.outputCalls == writes);
    assert(service.deadline(board.now(), board.edges) == service.outputDue);
    board.time = service.outputDue;
    board.outputs = true;
    service.step(board);
    assert(!service.statePending);

    // An actual pending FIFO edge still gets three read attempts and can
    // recover the controller; the output retry deadline does not block it.
    board.reads = false;
    ++board.edges;
    service.step(board);
    board.time = service.readDue;
    service.step(board);
    board.time = service.readDue;
    service.step(board);
    assert(service.recovering && board.released == 1 && board.resetCalls == 0);
    board.time = service.recoveryDue;
    board.reads = true;
    service.step(board);
    assert(board.resetCalls == 1 && service.seen == board.edges && !service.recovering);
    assert(board.powerCalls == 1);

    std::puts("PASS WN8030 idle polling, output retries, input recovery and one-shot power");
}
