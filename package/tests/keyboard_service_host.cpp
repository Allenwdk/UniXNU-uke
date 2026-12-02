// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "../KeyboardService.h"
#include <cassert>
#include <cstdio>

struct Board {
    uint64_t time = 1;
    uint32_t edges = 0, readCalls = 0, outputCalls = 0, powerCalls = 0, released = 0, resetCalls = 0;
    bool reads = true, outputs = true, connected = true, ready = false;
    unsigned queuedFrames = 0;
    bool empty = false;
    bool attached() const { return connected; }
    uint64_t now() const { return time; }
    uint32_t irqs() const { return edges; }
    bool dataReady() const {return ready || queuedFrames != 0;}
    int read() { ++readCalls; if (!reads) return -1; if (empty) return 0; if (queuedFrames) --queuedFrames; return 1; }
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
    assert(board.powerCalls == 7 && board.readCalls == 8 && board.outputCalls == 8);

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
    const unsigned powerBefore = board.powerCalls;
    // Polls and retries do not bring the next power vote forward.
    board.time = service.powerDue - 1;
    service.step(board);
    assert(board.powerCalls == powerBefore);
    board.time = service.powerDue;
    service.step(board);
    assert(board.powerCalls == powerBefore + 1);
    const unsigned outputsBefore = board.outputCalls;
    // A full idle minute continues the power lease without rewriting LEDs or
    // starting a controller recovery when its empty FIFO refuses a poll.
    board.reads = false;
    for (unsigned n = 0; n < 5; ++n) {
        board.time = service.powerDue;
        service.step(board);
        assert(!service.recovering && !service.readFailures);
    }
    assert(board.powerCalls == powerBefore + 6);
    assert(board.outputCalls == outputsBefore);
    board.connected = false;
    board.time = service.powerDue;
    service.step(board);
    assert(service.powerDue == UINT64_MAX && board.powerCalls == powerBefore + 6);

    // Uke IRQ is idle-high. No edges means no active drain, even with a
    // high line, and normal background reads remain at the 12-second cadence.
    KeyboardService idle;
    Board fifo;
    fifo.ready = fifo.empty = true;
    idle.pollDue = 12000;
    for (unsigned i = 0; i < 1200; ++i) {
        fifo.time = i * 10 + 1;
        idle.step(fifo);
        assert(!idle.recovering && !idle.readFailures);
    }
    assert(fifo.readCalls == 0);
    fifo.time = 12000;
    idle.step(fifo);
    assert(fifo.readCalls == 1);
    idle.pollDue = UINT64_MAX;
    // An empty read after accumulated edges consumes their announcement;
    // it must neither spin on the high pin nor reset healthy firmware.
    for (unsigned i = 0; i < 1000; ++i) {
        ++fifo.edges;
        fifo.time += KeyboardService::retryMs;
        idle.step(fifo);
        assert(idle.seen == fifo.edges && !idle.recovering && !idle.readFailures);
    }
    const unsigned emptyReads = fifo.readCalls;
    fifo.time += KeyboardService::retryMs;
    idle.step(fifo);
    assert(fifo.readCalls == emptyReads);
    fifo.empty = false;
    fifo.edges += 4;
    fifo.time += KeyboardService::retryMs;
    idle.step(fifo);
    assert(idle.seen == fifo.edges && fifo.readCalls == emptyReads + 1);

    std::puts("PASS WN8030 idle polling, output retries, input recovery, periodic power and detach cancellation");
}
