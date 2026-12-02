/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include "UkeFastRpcDma.h"
#include "UkeFastRpcCore.h"
#include "ArmSmmu4KMmio.h"
#include "ArmSmmu4KStreams.h"
#include "UkeUsbBoard.h"
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOLib.h>

namespace {
constexpr uint64_t kAppsSmmu = 0x15000000;
constexpr uint32_t kRegisterBytes = 0x100000;
constexpr uint32_t kFault = 2u << 16;
constexpr unsigned kStreamsPerDomain = 4, kTablesPages = 8;
constexpr unsigned kPoll = 10000;
// Uke Linux's qualified CB3/CB5 mapping, with OEM masks expanded.
constexpr uint16_t kSids[2][kStreamsPerDomain] = {
    {0x1003, 0x1083, 0x1043, 0x1063},
    {0x1005, 0x1085, 0x1045, 0x1065},
};
static_assert((kSids[0][0] & 0xf) == UKE_FASTRPC_ROOT_CB);
static_assert((kSids[1][0] & 0xf) == UKE_FASTRPC_SENSORS_CB);

struct Contiguous {
    IOBufferMemoryDescriptor *descriptor;
    uint8_t *base;
    uint64_t physical;
    bool prepared;
};

struct Domain {
    Contiguous data, tables;
    ArmSmmu4KConfig config;
    ArmSmmu4KResult result;
    ArmSmmu4KContextConfig context;
    ArmSmmu4KStreamState streamState;
    ArmSmmu4KStream streams[kStreamsPerDomain];
    unsigned bank;
};

Domain gDomain[2];
IOMemoryMap *gMap;
ArmSmmu4KMmio gMmio;
ArmSmmu4KIo gIo;
bool gAttempted, gReady;

void release(Contiguous &memory)
{
    if (memory.descriptor) {
        if (memory.prepared) memory.descriptor->complete();
        memory.descriptor->release();
    }
    memory = {};
}

bool allocate(Contiguous &memory, uint64_t bytes, unsigned paBits)
{
    const uint64_t mask = ((uint64_t(1) << paBits) - 1) & ~uint64_t(UkeFastRpcDmaPage - 1);
    memory.descriptor = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(kernel_task,
        IOOptionBits(kIODirectionInOut) | IOOptionBits(kIOMemoryPhysicallyContiguous) |
        IOOptionBits(kIOMemoryMapperNone) | IOOptionBits(kIOMapWriteCombineCache), bytes, mask);
    if (!memory.descriptor || memory.descriptor->prepare() != kIOReturnSuccess) {
        release(memory);
        return false;
    }
    memory.prepared = true;
    IOByteCount span = 0;
    memory.physical = memory.descriptor->getPhysicalSegment(0, &span, kIOMemoryMapperNone);
    memory.base = static_cast<uint8_t *>(memory.descriptor->getBytesNoCopy());
    if (!memory.base || !memory.physical || (memory.physical & (UkeFastRpcDmaPage - 1)) ||
        span < bytes || memory.physical > (uint64_t(1) << paBits) - bytes) {
        release(memory);
        return false;
    }
    bzero(memory.base, bytes);
    return true;
}

uint32_t read(unsigned offset)
{
    uint32_t value = 0;
    gIo.read32(gIo.cookie, offset, &value);
    return value;
}

bool selectResources(unsigned id0, unsigned id1)
{
    const unsigned slots = id0 & 0xff, banks = id1 & 0xff, stage2 = (id1 >> 16) & 0xff;
    const unsigned page = id1 >> 31 ? 65536 : 4096;
    const unsigned groups = 2u << ((id1 >> 28) & 7);
    if (!slots || slots > 128 || banks > groups || size_t(2) * groups * page > kRegisterBytes || stage2 >= banks) {
        IOLog("UKE FastRPC: SMMU geometry slots=%u banks=%u stage2=%u groups=%u page=%u\n",
              slots, banks, stage2, groups, page);
        return false;
    }
    const bool exids = id0 & (1u << 8);
    bool usedBank[256] = {};
    unsigned freeSlot[2 * kStreamsPerDomain], found = 0;
    for (unsigned i = 0; i < slots; ++i) {
        const uint32_t smr = read(0x800 + 4 * i), s2cr = read(0xc00 + 4 * i);
        const bool valid = exids ? s2cr & (1u << 10) : smr >> 31;
        if (valid) {
            if (!(s2cr & (3u << 16))) usedBank[s2cr & 0xff] = true;
            const uint32_t mask = (smr >> 16) & (exids ? 0xffff : 0x7fff);
            for (const auto &sids : kSids)
                for (uint16_t sid : sids)
                    if (!((sid ^ smr) & 0xffff & ~mask)) {
                        IOLog("UKE FastRPC: SMMU route conflict sid=%x slot=%u smr=%08x s2cr=%08x\n",
                              sid, i, smr, s2cr);
                        return false;
                    }
        } else if (found < sizeof freeSlot / sizeof *freeSlot &&
                   (!s2cr || (s2cr & ~0xffu) == kFault)) {
            freeSlot[found++] = i;
        }
    }
    if (found != sizeof freeSlot / sizeof *freeSlot) {
        IOLog("UKE FastRPC: SMMU available faulted slots=%u need=%u\n", found, 2 * kStreamsPerDomain);
        return false;
    }
    unsigned high = banks;
    for (unsigned i = 0; i < 2; ++i) {
        bool selected = false;
        while (high > stage2) {
            const unsigned candidate = --high;
            const unsigned base = (groups + candidate) * page;
            // Unassigned banks can retain disabled SCTLR settings and
            // implementation-specific CBAR/CBA2R values. Only M and an
            // already-owned stream make a bank unavailable. Programming the
            // disabled context below overwrites the complete owned image.
            const uint32_t sctlr = read(base);
            if (usedBank[candidate] || (sctlr & 1u))
                continue;
            gDomain[i].bank = candidate;
            IOLog("UKE FastRPC: SMMU selected domain=%u bank=%u sctlr=%08x\n",
                  i, candidate, sctlr);
            selected = true;
            break;
        }
        if (!selected) {
            IOLog("UKE FastRPC: SMMU no unassigned disabled context domain=%u\n", i);
            return false;
        }
        for (unsigned j = 0; j < kStreamsPerDomain; ++j)
            gDomain[i].streams[j] = {freeSlot[i * kStreamsPerDomain + j], kSids[i][j]};
    }
    return true;
}

bool setup(unsigned index)
{
    Domain &d = gDomain[index];
    for (const auto &stream : d.streams) {
        const unsigned offset = 0xc00 + 4 * stream.slot;
        if (gIo.write32(gIo.cookie, offset, kFault) || gIo.barrier(gIo.cookie) || read(offset) != kFault) {
            IOLog("UKE FastRPC: SMMU cannot arm fault slot=%u s2cr=%08x\n", stream.slot, read(offset));
            return false;
        }
    }
    ArmSmmu4KStreamResult streams;
    const auto preflight = ArmSmmu4KCheckFaultedStreams(&gIo, d.streams, kStreamsPerDomain, d.bank, &streams);
    if (preflight != ArmSmmu4KSuccess) {
        IOLog("UKE FastRPC: stream preflight domain=%u bank=%u status=%d\n", index, d.bank, preflight);
        return false;
    }
    ArmSmmu4KProgramResult registers;
    const auto programmed = ArmSmmu4KProgramDisabledContext(&gIo, d.bank, &d.context, kPoll, &registers);
    if (programmed != ArmSmmu4KSuccess) {
        IOLog("UKE FastRPC: context domain=%u bank=%u status=%d stage=%u sctlr=%08x fsr=%08x\n",
              index, d.bank, programmed, registers.phase, registers.readback.sctlr, registers.fault_status);
        return false;
    }
    const auto attached = ArmSmmu4KAttachStreams(&gIo, &d.streamState, d.streams, kStreamsPerDomain, d.bank,
                                               &d.context, &streams);
    IOLog("UKE FastRPC: DMA domain=%u bank=%u streams=%u status=%d\n",
          index, d.bank, streams.streams_verified, attached);
    return attached == ArmSmmu4KSuccess;
}
}

bool uke_fastrpc_dma_prepare()
{
    AppsSmmuLock lock;
    if (!lock.ready() || gAttempted) return gReady;
    gAttempted = true;
    IODeviceMemory *memory = IODeviceMemory::withRange(kAppsSmmu, kRegisterBytes);
    gMap = memory ? memory->map(kIOMapAnywhere | kIOMapInhibitCache) : nullptr;
    if (memory) memory->release();
    if (!gMap || !gMap->getVirtualAddress()) {
        IOLog("UKE FastRPC: cannot map apps SMMU\n");
        return false;
    }
    gMmio = {reinterpret_cast<volatile uint8_t *>(gMap->getVirtualAddress()), kRegisterBytes};
    if (ArmSmmu4KBindMmio(&gMmio, &gIo) != ArmSmmu4KSuccess) return false;
    const unsigned id0 = read(0x20), id1 = read(0x24), id2 = read(0x28);
    const uint32_t scr0 = read(0), gfsr = read(0x48);
    constexpr unsigned widths[] = {32, 36, 40, 42, 44, 48};
    const unsigned oas = (id2 >> 4) & 0xf;
    if (oas >= sizeof widths / sizeof *widths || !(id0 & (1u << 27)) || !(id0 & (1u << 30)) ||
        !(id2 & (1u << 12)) || (scr0 & 0x407) != 0x406 || gfsr) {
        IOLog("UKE FastRPC: SMMU capability id=%08x/%08x/%08x scr0=%08x gfsr=%08x\n",
              id0, id1, id2, scr0, gfsr);
        return false;
    }
    if (!selectResources(id0, id1)) return false;
    const unsigned paBits = widths[oas];
    for (Domain &d : gDomain) {
        if (!allocate(d.data, UkeFastRpcDmaBytes, paBits) ||
            !allocate(d.tables, kTablesPages * UkeFastRpcDmaPage, paBits)) {
            IOLog("UKE FastRPC: DMA allocation bank=%u width=%u data=%u tables=%u\n",
                  d.bank, paBits, d.data.prepared, d.tables.prepared);
            for (Domain &item : gDomain) {release(item.data); release(item.tables);}
            return false;
        }
        d.config = {32, paBits, d.tables.physical, UkeFastRpcDmaBytes / UkeFastRpcDmaPage};
        const ArmSmmu4KRange range = {UkeFastRpcDmaIova, d.data.physical, UkeFastRpcDmaBytes,
            ArmSmmu4KRead | ArmSmmu4KWrite, 0, 3};
        const auto status = ArmSmmu4KBuild(&d.config, &range, 1, reinterpret_cast<uint64_t *>(d.tables.base),
                                          kTablesPages, &d.result);
        if (status != ArmSmmu4KSuccess) {
            IOLog("UKE FastRPC: DMA tables bank=%u status=%d\n", d.bank, status);
            for (Domain &item : gDomain) {release(item.data); release(item.tables);}
            return false;
        }
        d.context.lower = &d.config;
        d.context.lower_tables = &d.result;
        d.context.asid = d.bank + 1;
    }
    // Tables and buffers have uncached CPU aliases. Order their writes before enabling DMA.
    gIo.barrier(gIo.cookie);
    if (!setup(0)) return false;
    if (!setup(1)) {
        ArmSmmu4KStreamResult result;
        ArmSmmu4KFaultStreams(&gIo, &gDomain[0].streamState, &result);
        return false;
    }
    gReady = true;
    return true;
}

uint8_t *uke_fastrpc_dma_base(unsigned domain)
{
    return gReady && domain < 2 ? gDomain[domain].data.base : nullptr;
}

uint64_t uke_fastrpc_dma_address(unsigned domain, uint32_t offset)
{
    if (!gReady || domain >= 2 || offset >= UkeFastRpcDmaBytes) return 0;
    const unsigned cb = domain ? UKE_FASTRPC_SENSORS_CB : UKE_FASTRPC_ROOT_CB;
    return (uint64_t(cb) << 32) | (UkeFastRpcDmaIova + offset);
}
