/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include "../UkeFastRpcCore.h"

#include <assert.h>
#include <errno.h>
#include <stdio.h>
#include <string.h>

enum { kPageSize = 4096 };
static _Alignas(16384) uint8_t root_dma[kPageSize];
static _Alignas(16384) uint8_t sensor_dma[UKE_FASTRPC_MAX_LEASE];
static uint8_t sensor_input[4096];

static uint64_t get(const uint8_t *p, unsigned size)
{
    uint64_t value = 0;
    for (unsigned i = 0; i < size; ++i)
        value |= (uint64_t)p[i] << (8 * i);
    return value;
}

static bool reply(UkeFastRpcCore *core, UkeFastRpcTicket ticket, int32_t status, uint32_t flags,
                  uint32_t version, unsigned size, UkeFastRpcCompletion *out)
{
    uint8_t response[24] = {0};
    for (unsigned i = 0; i < 8; ++i)
        response[i] = ticket >> (i * 8);
    for (unsigned i = 0; i < 4; ++i) {
        response[8 + i] = (uint32_t)status >> (i * 8);
        response[12 + i] = flags >> (i * 8);
        response[20 + i] = version >> (i * 8);
    }
    return uke_fastrpc_receive(core, response, size, out);
}

static void verify_layout_and_phases(void)
{
    UkeFastRpcCore core;
    uke_fastrpc_init(&core);
    const UkeFastRpcLease root = {
        .host_base = root_dma, .dsp_address = 0x301000000, .capacity = sizeof(root_dma),
        .page_size = kPageSize, .cookie = &core,
    };
    const uint8_t app_pid[] = {0x78, 0x56, 0x34, 0x12};
    const UkeFastRpcArg attach_arg = {app_pid, sizeof(app_pid)};
    const UkeFastRpcCall attach = {
        .pid = 0, .tid = 9, .pd = UKE_FASTRPC_ROOT_PD, .handle = UKE_FASTRPC_INIT_HANDLE,
        .scalar = UKE_FASTRPC_SCALAR(0, 1, 0), .timeout_ms = 4000,
        .args = &attach_arg, .arg_count = 1,
    };
    UkeFastRpcTicket ticket = 0;
    uint8_t request[UKE_FASTRPC_REQUEST_SIZE];
    memset(root_dma, 0xa5, sizeof(root_dma));
    assert(!uke_fastrpc_invoke(&core, &attach, &root, 100, request, &ticket));
    const uint8_t expected[] = {
        0,0,0,0, 9,0,0,0, 0,0,1,0,0,0,0,0, 1,0,0,0, 0,0,1,0,
        0,0,0,1,3,0,0,0, 0,16,0,0,0,0,0,0,
    };
    assert(sizeof(expected) == sizeof(request) && !memcmp(request, expected, sizeof(request)));
    assert(get(root_dma, 8) == (uintptr_t)root_dma + 640 && get(root_dma + 8, 8) == 4);
    assert(get(root_dma + 16, 4) == 1 && get(root_dma + 20, 4) == 0);
    assert(get(root_dma + 24, 8) == root.dsp_address && get(root_dma + 32, 8) == kPageSize);
    for (unsigned i = 40; i < 640; ++i)
        assert(!root_dma[i]);
    assert(!memcmp(root_dma + 640, app_pid, sizeof(app_pid)));
    assert(!root_dma[kPageSize - 1]);

    UkeFastRpcCompletion out;
    assert(!reply(&core, ticket, 0, 0, 0, 16, &out)); /* Not queued. */
    assert(uke_fastrpc_wait_ms(&core, 100) == UINT32_MAX);
    UkeFastRpcLease unsent;
    assert(uke_fastrpc_unsent(&core, ticket, &unsent));
    assert(unsent.cookie == root.cookie && !uke_fastrpc_queued(&core, ticket));
    assert(!uke_fastrpc_unsent(&core, ticket, &unsent));

    const UkeFastRpcTicket old = ticket;
    assert(!uke_fastrpc_invoke(&core, &attach, &root, 100, request, &ticket));
    assert(ticket != old && uke_fastrpc_queued(&core, ticket));
    assert(!uke_fastrpc_queued(&core, ticket) && !uke_fastrpc_unsent(&core, ticket, &unsent));
    assert(!reply(&core, old, 0, 0, 0, 16, &out));
    assert(!reply(&core, ticket | 2, 0, 0, 0, 16, &out)); /* Wrong PD. */
    assert(!reply(&core, ticket, 0, 1, 2, 24, &out)); /* DSP early response. */
    assert(!reply(&core, ticket, 0, 2, 2, 24, &out)); /* DSP early signal. */
    assert(!reply(&core, ticket, 0, 0, 3, 24, &out)); /* Unknown extension. */
    assert(!reply(&core, ticket, 0, 0, 0, 15, &out));
    assert(uke_fastrpc_wait_ms(&core, 100) == 4000);
    assert(reply(&core, ticket, INT32_MIN, 0, 0, 16, &out));
    assert(out.status == INT32_MIN && out.output_count == 0 && !out.timed_out);
    assert(!reply(&core, ticket, 0, 0, 0, 16, &out));
}

static void verify_concurrency_and_recovery(void)
{
    UkeFastRpcCore core;
    uke_fastrpc_init(&core);
    const UkeFastRpcLease root = {
        .host_base = root_dma, .dsp_address = 0x301000000, .capacity = sizeof(root_dma),
        .page_size = kPageSize, .cookie = root_dma,
    };
    const UkeFastRpcLease sensor = {
        .host_base = sensor_dma, .dsp_address = 0x501000000, .capacity = sizeof(sensor_dma),
        .page_size = 16384, .cookie = sensor_dma,
    };
    /* OEM next2 arguments: fixed scalar input, previous result bytes, fixed
     * scalar output, and returned reverse-argument bytes. */
    const UkeFastRpcArg arguments[] = {
        {sensor_input, 16}, {sensor_input, sizeof(sensor_input)}, {NULL, 16}, {NULL, 256 * 1024},
    };
    UkeFastRpcCall call = {
        .pid = 5, .tid = 9, .pd = UKE_FASTRPC_SENSORS_PD, .handle = 7,
        .scalar = UKE_FASTRPC_SCALAR(4, 2, 2), .timeout_ms = 100,
        .args = arguments, .arg_count = 4,
    };
    uint8_t request[UKE_FASTRPC_REQUEST_SIZE];
    UkeFastRpcTicket sensor_ticket, root_ticket;
    assert(uke_fastrpc_invoke(&core, &call, &root, 0, request, &sensor_ticket) == -EINVAL);
    memset(sensor_input, 0xd3, sizeof(sensor_input));
    assert(!uke_fastrpc_invoke(&core, &call, &sensor, 0, request, &sensor_ticket));
    assert((sensor_ticket & 3) == UKE_FASTRPC_SENSORS_PD);
    assert(get(request + 24, 8) == sensor.dsp_address && get(request + 32, 8) == 278528);
    assert(get(sensor_dma + 48, 8) == (uintptr_t)sensor_dma + 5120);
    assert(get(sensor_dma + 56, 8) == 256 * 1024);
    assert(get(sensor_dma + 144, 8) == sensor.dsp_address);
    assert(get(sensor_dma + 152, 8) == 278528);
    assert(!memcmp(sensor_dma + 768, sensor_input, 16));
    assert(!memcmp(sensor_dma + 896, sensor_input, sizeof(sensor_input)));
    assert(uke_fastrpc_queued(&core, sensor_ticket));

    call = (UkeFastRpcCall){
        .pid = 5, .tid = 10, .pd = UKE_FASTRPC_ROOT_PD, .handle = 0,
        .scalar = UKE_FASTRPC_SCALAR(3, 0, 0), .timeout_ms = 200,
    };
    assert(!uke_fastrpc_invoke(&core, &call, &root, 0, request, &root_ticket));
    assert(!get(request + 16, 4)); /* remotectl is static handle 0. */
    assert(root_ticket != sensor_ticket && uke_fastrpc_queued(&core, root_ticket));
    assert(uke_fastrpc_wait_ms(&core, 90) == 10);
    UkeFastRpcTicket expired;
    assert(!uke_fastrpc_expire(&core, 99, &expired));
    assert(uke_fastrpc_expire(&core, 100, &expired) && expired == sensor_ticket);
    assert(!uke_fastrpc_expire(&core, 101, &expired));
    assert(uke_fastrpc_wait_ms(&core, 101) == 99);

    UkeFastRpcCompletion out;
    assert(reply(&core, root_ticket, 0, 3, 2, 24, &out));
    assert(out.lease.cookie == root_dma && out.ticket == root_ticket && !out.status);
    assert(uke_fastrpc_wait_ms(&core, 101) == UINT32_MAX);
    call.pd = UKE_FASTRPC_SENSORS_PD;
    assert(uke_fastrpc_invoke(&core, &call, &sensor, 101, request, &root_ticket) == -EBUSY);
    assert(reply(&core, sensor_ticket & ~UINT64_C(3), 0, 0, 2, 24, &out));
    assert(out.timed_out && out.status == -ETIMEDOUT && out.output_count == 0);
    assert(out.lease.cookie == sensor_dma && out.ticket == sensor_ticket);

    call.scalar = UKE_FASTRPC_SCALAR(4, 2, 2);
    call.args = arguments;
    call.arg_count = 4;
    UkeFastRpcTicket fresh;
    assert(!uke_fastrpc_invoke(&core, &call, &sensor, 200, request, &fresh));
    assert(uke_fastrpc_queued(&core, fresh));
    assert(!reply(&core, sensor_ticket, 0, 3, 2, 24, &out));
    memset(sensor_dma + 5120, 0xe1, 256 * 1024);
    /* Even if the DSP changes its descriptors, return only host-owned views. */
    memset(sensor_dma + 48, 0xff, 16);
    assert(reply(&core, fresh, 0, 0, 2, 24, &out));
    assert(out.output_count == 2 && out.output[0].size == 16);
    assert(out.output[1].data == sensor_dma + 5120 && out.output[1].size == 256 * 1024);
    assert(*(const uint8_t *)out.output[1].data == 0xe1);

    assert(!uke_fastrpc_invoke(&core, &call, &sensor, 300, request, &fresh));
    assert(uke_fastrpc_queued(&core, fresh));
    assert(uke_fastrpc_quiesce(&core, &out));
    assert(out.ticket == fresh && out.status == -ECANCELED && out.output_count == 0);
    assert(!uke_fastrpc_quiesce(&core, &out));
    assert(!reply(&core, fresh, 0, 0, 2, 24, &out));
}

int main(void)
{
    verify_layout_and_phases();
    verify_concurrency_and_recovery();
    puts("uke FastRPC wire/leases passed");
}
