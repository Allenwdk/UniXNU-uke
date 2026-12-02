/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#ifndef UKE_FAST_RPC_CORE_H
#define UKE_FAST_RPC_CORE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

enum {
    UKE_FASTRPC_ROOT_PD = 0,
    UKE_FASTRPC_SENSORS_PD = 2,
    UKE_FASTRPC_ROOT_CB = 3,
    UKE_FASTRPC_SENSORS_CB = 5,
    UKE_FASTRPC_INIT_HANDLE = 1,
    UKE_FASTRPC_REQUEST_SIZE = 40,
    UKE_FASTRPC_MAX_ARGS = 8,
    UKE_FASTRPC_SLOTS = 4,
    UKE_FASTRPC_MAX_LEASE = 512 * 1024,
};

#define UKE_FASTRPC_SCALAR(method, in, out) \
    (((uint32_t)(method) << 24) | ((uint32_t)(in) << 16) | ((uint32_t)(out) << 8))

typedef struct {
    const void *input; /* Required for a nonempty input; NULL for outputs. */
    uint32_t size;
} UkeFastRpcArg;

typedef struct {
    uint32_t pid, tid, handle, scalar, pd, timeout_ms;
    const UkeFastRpcArg *args; /* Input arguments followed by output arguments. */
    unsigned arg_count;
} UkeFastRpcCall;

typedef struct {
    void *host_base;
    uint64_t dsp_address; /* Context bank in the upper word, DMA32 IOVA below. */
    uint32_t capacity, page_size;
    void *cookie;
} UkeFastRpcLease;

typedef uint64_t UkeFastRpcTicket;

typedef struct {
    const void *data;
    uint32_t size;
} UkeFastRpcOutput;

typedef struct {
    UkeFastRpcTicket ticket;
    UkeFastRpcLease lease;
    int32_t status;
    bool timed_out;
    unsigned output_count;
    UkeFastRpcOutput output[UKE_FASTRPC_MAX_ARGS];
} UkeFastRpcCompletion;

typedef struct {
    UkeFastRpcTicket ticket;
    UkeFastRpcLease lease;
    uint64_t deadline;
    unsigned state, output_count;
    uint32_t output_offset[UKE_FASTRPC_MAX_ARGS], output_size[UKE_FASTRPC_MAX_ARGS];
} UkeFastRpcSlot;

typedef struct {
    uint64_t sequence;
    UkeFastRpcSlot slots[UKE_FASTRPC_SLOTS];
} UkeFastRpcCore;

/* Call on one serialized thread. Ownership passes to the core on invoke success. */
void uke_fastrpc_init(UkeFastRpcCore *core);
int uke_fastrpc_invoke(UkeFastRpcCore *core, const UkeFastRpcCall *call,
                      const UkeFastRpcLease *lease, uint64_t now_ms,
                      uint8_t wire[UKE_FASTRPC_REQUEST_SIZE], UkeFastRpcTicket *ticket);
/* Mark a successful transport enqueue. Its matching ACK is now required for release. */
bool uke_fastrpc_queued(UkeFastRpcCore *core, UkeFastRpcTicket ticket);
bool uke_fastrpc_unsent(UkeFastRpcCore *core, UkeFastRpcTicket ticket, UkeFastRpcLease *lease);
/* A final response returns ownership. Invalidate/synchronize the lease before reading output views. */
bool uke_fastrpc_receive(UkeFastRpcCore *core, const uint8_t *wire, size_t size,
                        UkeFastRpcCompletion *completion);
/* Reports each timeout once. Retains timed-out leases while DSP access is possible. */
bool uke_fastrpc_expire(UkeFastRpcCore *core, uint64_t now_ms, UkeFastRpcTicket *ticket);
uint32_t uke_fastrpc_wait_ms(const UkeFastRpcCore *core, uint64_t now_ms);
/* Drain one lease after the platform has revoked DSP DMA or proved it stopped. */
bool uke_fastrpc_quiesce(UkeFastRpcCore *core, UkeFastRpcCompletion *completion);

#ifdef __cplusplus
}
#endif

#endif
