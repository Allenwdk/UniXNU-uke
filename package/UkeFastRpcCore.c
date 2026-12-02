/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * Wire and DMA layout independently encoded from QCOM SM8650's adsprpc.c
 * and adsprpc_shared.h at 9f97a168359d55d3e1806a6c568bb285cfd6a906.
 * Compare mainline Linux drivers/misc/fastrpc.c for the original response.
 */
#include "UkeFastRpcCore.h"
#ifdef KERNEL
#include <libkern/libkern.h>
#include <sys/errno.h>
#else
#include <errno.h>
#include <string.h>
#endif

enum {
    kContextSlotShift = 6, kJobShift = 16, kPdMask = 3,
    kArgBytes = 16, kIncludeBytes = 8, kPageBytes = 16,
    kMetadataTail = 16 * 8 + 64 * 4 + 12 * 8 + 4,
    kArgAlignment = 128, kResponseSize = 16, kResponse2Size = 24,
    kNormalResponse = 0, kCompleteSignal = 3, kResponse2Version = 2,
    kFree = 0, kStaged, kQueued, kTimedOut,
};

static void write_le(uint8_t *wire, uint64_t value, unsigned size)
{
    for (unsigned i = 0; i < size; ++i)
        wire[i] = (uint8_t)(value >> (8 * i));
}

static uint64_t read_le(const uint8_t *wire, unsigned size)
{
    uint64_t value = 0;
    for (unsigned i = 0; i < size; ++i)
        value |= (uint64_t)wire[i] << (8 * i);
    return value;
}

static uint32_t align(uint32_t value, uint32_t alignment)
{
    return (value + alignment - 1) & ~(alignment - 1);
}

static bool overlaps(uint64_t a, uint32_t a_size, uint64_t b, uint32_t b_size)
{
    return a < b ? b - a < a_size : a - b < b_size;
}

static bool valid_lease(const UkeFastRpcLease *l, uint32_t cb)
{
    const uintptr_t host = (uintptr_t)l->host_base;
    const uint32_t base = (uint32_t)l->dsp_address;
    const uint32_t page = l->page_size;
    return host && base && (page == 4096 || page == 16384) &&
        (l->dsp_address >> 32) == cb && l->capacity && l->capacity <= UKE_FASTRPC_MAX_LEASE &&
        !((host | base | l->capacity) & (page - 1)) &&
        host <= UINTPTR_MAX - l->capacity && (uint64_t)base + l->capacity <= (1ULL << 32);
}

static UkeFastRpcSlot *get_slot(UkeFastRpcCore *core, UkeFastRpcTicket ticket)
{
    const unsigned slot = (ticket >> kContextSlotShift) & 1023;
    if (slot >= UKE_FASTRPC_SLOTS || !core->slots[slot].state ||
        core->slots[slot].ticket != ticket)
        return NULL;
    return &core->slots[slot];
}

void uke_fastrpc_init(UkeFastRpcCore *core)
{
    memset(core, 0, sizeof(*core));
}

int uke_fastrpc_invoke(UkeFastRpcCore *core, const UkeFastRpcCall *call,
                      const UkeFastRpcLease *lease, uint64_t now,
                      uint8_t wire[UKE_FASTRPC_REQUEST_SIZE], UkeFastRpcTicket *ticket)
{
    if (!core || !call || !lease || !wire || !ticket ||
        !call->timeout_ms || (call->scalar & 0xe00000ff) ||
        (call->pd != UKE_FASTRPC_ROOT_PD && call->pd != UKE_FASTRPC_SENSORS_PD))
        return -EINVAL;
    const unsigned inputs = (call->scalar >> 16) & 255;
    const unsigned outputs = (call->scalar >> 8) & 255;
    const unsigned count = inputs + outputs;
    const uint32_t cb = call->pd == UKE_FASTRPC_ROOT_PD ? UKE_FASTRPC_ROOT_CB : UKE_FASTRPC_SENSORS_CB;
    if (count != call->arg_count || count > UKE_FASTRPC_MAX_ARGS || (count && !call->args) ||
        !valid_lease(lease, cb))
        return -EINVAL;

    unsigned slot = UKE_FASTRPC_SLOTS;
    for (unsigned i = 0; i < UKE_FASTRPC_SLOTS; ++i) {
        const UkeFastRpcSlot *active = &core->slots[i];
        if (!active->state) {
            if (slot == UKE_FASTRPC_SLOTS)
                slot = i;
        } else if (overlaps((uintptr_t)active->lease.host_base, active->lease.capacity,
                            (uintptr_t)lease->host_base, lease->capacity) ||
                   overlaps(active->lease.dsp_address, active->lease.capacity,
                            lease->dsp_address, lease->capacity)) {
            return -EBUSY;
        }
    }
    if (slot == UKE_FASTRPC_SLOTS)
        return -EBUSY;
    if (core->sequence == UINT64_MAX >> kJobShift)
        return -EOVERFLOW;

    const uint32_t page = lease->page_size;
    uint32_t used = count * (kArgBytes + kIncludeBytes + kPageBytes) + kMetadataTail;
    uint32_t offsets[UKE_FASTRPC_MAX_ARGS] = {0};
    for (unsigned i = 0; i < count; ++i) {
        const UkeFastRpcArg *arg = &call->args[i];
        if ((i < inputs && arg->size && !arg->input) || (i >= inputs && arg->input))
            return -EINVAL;
        if (!arg->size)
            continue;
        if (i < inputs && overlaps((uintptr_t)arg->input, arg->size,
                                  (uintptr_t)lease->host_base, lease->capacity))
            return -EINVAL;
        used = align(used, kArgAlignment);
        if (used > lease->capacity || arg->size > lease->capacity - used)
            return -ENOSPC;
        offsets[i] = used;
        used += arg->size;
    }
    if (used > lease->capacity)
        return -ENOSPC;
    const uint32_t mapped = align(used, page);
    uint8_t *mem = lease->host_base;
    memset(mem, 0, mapped);

    UkeFastRpcSlot *s = &core->slots[slot];
    s->lease = *lease;
    s->ticket = (++core->sequence << kJobShift) | (slot << kContextSlotShift) | call->pd;
    s->output_count = outputs;
    s->deadline = now > UINT64_MAX - call->timeout_ms ? UINT64_MAX : now + call->timeout_ms;
    s->state = kStaged;
    for (unsigned i = 0; i < count; ++i) {
        const UkeFastRpcArg *arg = &call->args[i];
        uint8_t *remote = mem + i * kArgBytes;
        uint8_t *list = mem + count * kArgBytes + i * kIncludeBytes;
        uint8_t *pages = mem + count * (kArgBytes + kIncludeBytes) + i * kPageBytes;
        const uint32_t offset = offsets[i];
        write_le(list + 4, i, 4);
        if (arg->size) {
            const uint32_t page_offset = offset & ~(page - 1);
            write_le(remote, (uintptr_t)mem + offset, 8);
            write_le(remote + 8, arg->size, 8);
            write_le(list, 1, 4);
            write_le(pages, lease->dsp_address + page_offset, 8);
            write_le(pages + 8, align(offset + arg->size, page) - page_offset, 8);
            if (i < inputs)
                memcpy(mem + offset, arg->input, arg->size);
        }
        if (i >= inputs) {
            s->output_offset[i - inputs] = offset;
            s->output_size[i - inputs] = arg->size;
        }
    }
    write_le(wire, call->pid, 4);
    write_le(wire + 4, call->tid, 4);
    write_le(wire + 8, s->ticket, 8);
    write_le(wire + 16, call->handle, 4);
    write_le(wire + 20, call->scalar, 4);
    write_le(wire + 24, lease->dsp_address, 8);
    write_le(wire + 32, mapped, 8);
    *ticket = s->ticket;
    return 0;
}

bool uke_fastrpc_queued(UkeFastRpcCore *core, UkeFastRpcTicket ticket)
{
    UkeFastRpcSlot *s = get_slot(core, ticket);
    if (!s || s->state != kStaged)
        return false;
    s->state = kQueued;
    return true;
}

bool uke_fastrpc_unsent(UkeFastRpcCore *core, UkeFastRpcTicket ticket, UkeFastRpcLease *lease)
{
    UkeFastRpcSlot *s = get_slot(core, ticket);
    if (!lease || !s || s->state != kStaged)
        return false;
    *lease = s->lease;
    memset(s, 0, sizeof(*s));
    return true;
}

static void finish(UkeFastRpcSlot *s, int32_t status, bool want_output, UkeFastRpcCompletion *out)
{
    memset(out, 0, sizeof(*out));
    out->ticket = s->ticket;
    out->lease = s->lease;
    out->timed_out = s->state == kTimedOut;
    out->status = out->timed_out ? -ETIMEDOUT : status;
    if (want_output && !out->status) {
        out->output_count = s->output_count;
        for (unsigned i = 0; i < s->output_count; ++i) {
            out->output[i].size = s->output_size[i];
            if (s->output_size[i])
                out->output[i].data = (uint8_t *)s->lease.host_base + s->output_offset[i];
        }
    }
    memset(s, 0, sizeof(*s));
}

bool uke_fastrpc_receive(UkeFastRpcCore *core, const uint8_t *wire, size_t size,
                        UkeFastRpcCompletion *out)
{
    if (!wire || !out || (size != kResponseSize && size != kResponse2Size))
        return false;
    if (size == kResponse2Size) {
        const uint32_t flags = (uint32_t)read_le(wire + 12, 4);
        if (read_le(wire + 20, 4) != kResponse2Version ||
            (flags != kNormalResponse && flags != kCompleteSignal))
            return false;
    }
    const UkeFastRpcTicket ticket = read_le(wire, 8);
    const unsigned slot = (ticket >> kContextSlotShift) & 1023;
    if (slot >= UKE_FASTRPC_SLOTS)
        return false;
    UkeFastRpcSlot *s = &core->slots[slot];
    if (s->state != kQueued && s->state != kTimedOut)
        return false;
    /* Firmware can clear the two PD bits on a response; job and slot still match. */
    if ((ticket & ~UINT64_C(3)) != (s->ticket & ~UINT64_C(3)) ||
        ((ticket & kPdMask) && ((ticket ^ s->ticket) & kPdMask)))
        return false;
    const uint32_t bits = (uint32_t)read_le(wire + 8, 4);
    const int32_t status = bits <= INT32_MAX ? (int32_t)bits : -1 - (int32_t)(UINT32_MAX - bits);
    finish(s, status, true, out);
    return true;
}

bool uke_fastrpc_expire(UkeFastRpcCore *core, uint64_t now, UkeFastRpcTicket *ticket)
{
    if (!ticket)
        return false;
    for (unsigned i = 0; i < UKE_FASTRPC_SLOTS; ++i) {
        UkeFastRpcSlot *s = &core->slots[i];
        if (s->state == kQueued && now >= s->deadline) {
            s->state = kTimedOut;
            *ticket = s->ticket;
            return true;
        }
    }
    return false;
}

uint32_t uke_fastrpc_wait_ms(const UkeFastRpcCore *core, uint64_t now)
{
    uint32_t wait = UINT32_MAX;
    for (unsigned i = 0; i < UKE_FASTRPC_SLOTS; ++i) {
        const UkeFastRpcSlot *s = &core->slots[i];
        if (s->state != kQueued)
            continue;
        if (s->deadline <= now)
            return 0;
        const uint64_t delay = s->deadline - now;
        const uint32_t limited = delay >= UINT32_MAX ? UINT32_MAX - 1 : (uint32_t)delay;
        if (limited < wait)
            wait = limited;
    }
    return wait;
}

bool uke_fastrpc_quiesce(UkeFastRpcCore *core, UkeFastRpcCompletion *out)
{
    if (!out)
        return false;
    for (unsigned i = 0; i < UKE_FASTRPC_SLOTS; ++i) {
        UkeFastRpcSlot *s = &core->slots[i];
        if (s->state) {
            finish(s, -ECANCELED, false, out);
            return true;
        }
    }
    return false;
}
