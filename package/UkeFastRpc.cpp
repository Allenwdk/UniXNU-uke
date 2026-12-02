/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include "ShengAdsp.h"
#include "UkeFastRpcCore.h"
#include "UkeFastRpcDma.h"
#include "UkeFastRpcFiles.h"
#include "UkeSscOemAssets.h"
#include <IOKit/IOLib.h>
#include <kern/clock.h>
#include <kern/thread.h>
#include <sys/errno.h>

extern "C" const UkeSscOemAssets *uke_ssc_assets_get();
void uke_ssc_seed_factory_registry(UkeFastRpcFiles *);

namespace {
constexpr unsigned kDomains = 2;
constexpr uint32_t kPid[kDomains] = {200, 201};
constexpr uint32_t kRpcTimeout = 5000;
constexpr uint32_t kSensorRetryMs = 1000;
// SERVREG can announce the sensor protection domain before its DSP endpoint
// accepts the first attach. A short stable-UP window avoids the observed
// 0x80000600 first attempt while preserving the existing retry path.
constexpr uint32_t kSensorStableUpMs = 250;
constexpr unsigned kDspUtilitiesHandle = 2;
constexpr uint32_t kDspAttributeCount = 255;
constexpr unsigned kDaemonNameSupport = 134;
constexpr unsigned kMaxMaps = 12;
constexpr uint32_t kLeaseBytes = UKE_FASTRPC_MAX_LEASE;

struct Invocation {
    UkeFastRpcTicket ticket;
    UkeFastRpcOut *outputs;
    unsigned count;
    int result;
    bool done, returned;
};

struct Mapping {
    uint64_t remote;
    uint32_t offset, bytes;
};

struct Session {
    unsigned index;
    uint32_t epoch, sensorGeneration;
    Invocation invocation;
    Mapping mapped[kMaxMaps];
};
Session gSessions[kDomains];
IOLock *gLock, *gFileLock;
ShengAdspChannel *gChannel;
UkeFastRpcFiles *gFiles;
UkeFastRpcCore gCore;
uint32_t gEpoch;
uint32_t gSensorGeneration;
bool gUp, gSensorUp, gRootReady, gNamedSensorAttach;
uint64_t gSensorStableDeadline;
char gSocId[16], gPlatformVersion[16];
const char *const kSocNames[] = {"hw_platform", "platform_subtype", "platform_subtype_id",
                                "platform_version", "soc_id"};

const char *socValue(const char *path)
{
    constexpr char prefix[] = "/sys/devices/soc0/";
    if (strncmp(path, prefix, sizeof prefix - 1)) return nullptr;
    path += sizeof prefix - 1;
    const char *const values[] = {"MTP\n", "Unknown\n", "0\n", gPlatformVersion, gSocId};
    for (unsigned i = 0; i < sizeof kSocNames / sizeof *kSocNames; ++i)
        if (!strcmp(path, kSocNames[i])) return values[i];
    return nullptr;
}

uint64_t nowMs()
{
    uint64_t ns;
    absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
    return ns / 1000000;
}

unsigned domain(unsigned pd) { return pd == UKE_FASTRPC_ROOT_PD ? 0 : 1; }

void disconnect(Invocation &call)
{
    if (!call.ticket || call.done) return;
    // Keep the DMA lease until the remote returns it.
    call.outputs = nullptr;
    call.result = -ENXIO;
    call.done = true;
    IOLockWakeup(gLock, &call, true);
}

bool connected(const Session &session)
{
    return gUp && session.epoch == gEpoch && (!session.index ||
        (gSensorUp && session.sensorGeneration == gSensorGeneration));
}

void state(void *, int up)
{
    IOLockLock(gLock);
    gUp = up;
    gRootReady = false;
    if (up) ++gEpoch;
    if (!up)
        for (auto &session : gSessions)
            disconnect(session.invocation);
    IOLockWakeup(gLock, &gUp, false);
    IOLockUnlock(gLock);
    IOLog("UKE FastRPC: channel up=%d epoch=%u\n", up, gEpoch);
}

void receive(void *, const uint8_t *wire, uint32_t length)
{
    IOLockLock(gLock);
    UkeFastRpcCompletion completion;
    if (uke_fastrpc_receive(&gCore, wire, length, &completion)) {
        auto &call = static_cast<Session *>(completion.lease.cookie)->invocation;
        if (call.ticket == completion.ticket) {
            call.returned = true;
            if (!call.done && !completion.timed_out) {
                // CPU and remote use the designated coherent/uncached DMA mapping.
                __asm__ volatile("dsb sy" ::: "memory");
                call.result = completion.status;
                if (!call.result && call.count != completion.output_count) call.result = -EIO;
                if (!call.result) {
                    for (unsigned i = 0; i < call.count; ++i) {
                        if (call.outputs[i].length != completion.output[i].size) {
                            call.result = -EIO;
                            break;
                        }
                        if (call.outputs[i].length)
                            memcpy(call.outputs[i].data, completion.output[i].data, call.outputs[i].length);
                    }
                }
                call.done = true;
                IOLockWakeup(gLock, &call, true);
            } else if (!call.outputs) {
                call.ticket = 0; // worker detached from a timed-out or disconnected lease
                IOLockWakeup(gLock, &gUp, false);
            }
        }
    }
    IOLockUnlock(gLock);
}

int invoke(void *, unsigned pd, uint32_t handle, uint32_t scalars,
           const UkeFastRpcIn *in, UkeFastRpcOut *out)
{
    if (pd != UKE_FASTRPC_ROOT_PD && pd != UKE_FASTRPC_SENSORS_PD) return -EINVAL;
    const unsigned inputCount = (scalars >> 16) & 0xff, outputCount = (scalars >> 8) & 0xff;
    if (inputCount + outputCount > UKE_FASTRPC_MAX_ARGS || (inputCount && !in) || (outputCount && !out))
        return -EINVAL;
    UkeFastRpcArg args[UKE_FASTRPC_MAX_ARGS] = {};
    for (unsigned i = 0; i < inputCount; ++i) {
        if (in[i].length > kLeaseBytes || (in[i].length && !in[i].data)) return -EINVAL;
        args[i] = {in[i].data, uint32_t(in[i].length)};
    }
    for (unsigned i = 0; i < outputCount; ++i) {
        if (out[i].length > kLeaseBytes || (out[i].length && !out[i].data)) return -EINVAL;
        args[inputCount + i].size = uint32_t(out[i].length);
    }
    Session &session = gSessions[domain(pd)];
    Invocation &call = session.invocation;
    IOLockLock(gLock);
    if (!connected(session) || call.ticket) {
        IOLockUnlock(gLock);
        return -ENXIO;
    }
    // The blocking listener read may wait for the next sensor file request.
    const bool blockingListener = (scalars >> 24 & 0x1f) == 4 && handle != UKE_FASTRPC_INIT_HANDLE;
    const uint32_t timeout = blockingListener ? UINT32_MAX : kRpcTimeout;
    const bool kernelCall = handle == UKE_FASTRPC_INIT_HANDLE ||
        (pd == UKE_FASTRPC_ROOT_PD && handle == kDspUtilitiesHandle &&
         scalars == UKE_FASTRPC_SCALAR(0, 1, 1));
    const UkeFastRpcCall request = {
        kernelCall ? 0u : kPid[session.index], kPid[session.index],
        handle, scalars, pd, timeout, args, inputCount + outputCount,
    };
    const UkeFastRpcLease lease = {
        uke_fastrpc_dma_base(session.index), uke_fastrpc_dma_address(session.index, 0),
        kLeaseBytes, UkeFastRpcDmaPage, &session,
    };
    uint8_t wire[UKE_FASTRPC_REQUEST_SIZE];
    call = {};
    const int prepared = uke_fastrpc_invoke(&gCore, &request, &lease, nowMs(), wire, &call.ticket);
    if (prepared) {
        IOLockUnlock(gLock);
        return -EINVAL;
    }
    __asm__ volatile("dsb sy" ::: "memory");
    if (sheng_adsp_send(gChannel, wire, sizeof wire)) {
        UkeFastRpcLease returned;
        uke_fastrpc_unsent(&gCore, call.ticket, &returned);
        call = {};
        IOLockUnlock(gLock);
        return -EIO;
    }
    uke_fastrpc_queued(&gCore, call.ticket);
    call.outputs = out;
    call.count = outputCount;
    uint64_t deadline;
    clock_interval_to_deadline(timeout, kMillisecondScale, &deadline);
    while (!call.done) {
        const int waited = IOLockSleepDeadline(gLock, &call, deadline, THREAD_UNINT);
        if (waited == THREAD_TIMED_OUT && !call.done) {
            UkeFastRpcTicket expired;
            while (uke_fastrpc_expire(&gCore, nowMs() + 1, &expired)) {
                for (auto &item : gSessions) {
                    Invocation &pending = item.invocation;
                    if (pending.ticket == expired && !pending.done) {
                        pending.outputs = nullptr;
                        pending.result = -ETIMEDOUT;
                        pending.done = true;
                        IOLockWakeup(gLock, &pending, true);
                    }
                }
            }
        }
    }
    const int result = call.result;
    const bool returned = call.returned;
    if (call.returned || !call.ticket) call = {};
    IOLockUnlock(gLock);
    if (result)
        IOLog("UKE FastRPC: invoke failed pd=%u handle=%08x scalar=%08x rc=%08x returned=%u\n",
              pd, handle, scalars, static_cast<unsigned>(result), unsigned(returned));
    return result;
}

int asset(void *, const char *path, const uint8_t **bytes, size_t *length)
{
    if (const char *value = socValue(path)) {
        *bytes = reinterpret_cast<const uint8_t *>(value);
        *length = strlen(value);
        return 0;
    }
    uint32_t size = 0;
    if (!uke_ssc_oem_find(uke_ssc_assets_get(), path, bytes, &size)) return ENOENT;
    *length = size;
    return 0;
}

int directory(void *, const char *path, uint32_t index, char *name, size_t capacity)
{
    if (!strcmp(path, "/sys/devices/soc0")) {
        if (index >= sizeof kSocNames / sizeof *kSocNames) return ENOENT;
        return strlcpy(name, kSocNames[index], capacity) >= capacity ? ENAMETOOLONG : 0;
    }
    const auto *assets = uke_ssc_assets_get();
    if (!assets) return ENOENT;
    const size_t prefix = strlen(path);
    char previous[104] = {};
    for (uint32_t i = 0; i < assets->count; ++i) {
        const char *candidate;
        const uint8_t *bytes;
        uint32_t size;
        if (!uke_ssc_oem_at(assets, i, &candidate, &bytes, &size) ||
            strncmp(candidate, path, prefix) || candidate[prefix] != '/') continue;
        const char *component = candidate + prefix + 1;
        const char *slash = strchr(component, '/');
        const size_t length = slash ? size_t(slash - component) : strlen(component);
        if (!length || length >= sizeof previous) continue;
        if (strlen(previous) == length && !memcmp(previous, component, length)) continue;
        if (index) {
            memcpy(previous, component, length);
            previous[length] = '\0';
            --index;
            continue;
        }
        if (length >= capacity) return ENAMETOOLONG;
        memcpy(name, component, length);
        name[length] = '\0';
        return 0;
    }
    return ENOENT;
}

void *allocate(void *, size_t bytes) { return IOMallocData(bytes); }
void deallocate(void *, void *ptr, size_t bytes) { IOFreeData(ptr, bytes); }
void lockFiles(void *) { IOLockLock(gFileLock); }
void unlockFiles(void *) { IOLockUnlock(gFileLock); }

int mapPages(void *, unsigned pd, int32_t, uint32_t, uint32_t flags,
             uint64_t hint, size_t length, uint64_t *apToken, uint64_t *dspVa)
{
    constexpr uint32_t addPages = 0x1000;
    if (flags != addPages || hint || !length || length > UkeFastRpcDmaBytes - kLeaseBytes) return EINVAL;
    const unsigned index = domain(pd);
    const uint32_t bytes = (uint32_t(length) + UkeFastRpcDmaPage - 1) & ~(UkeFastRpcDmaPage - 1);
    auto &mappings = gSessions[index].mapped;
    Mapping *available = nullptr;
    uint32_t cursor = kLeaseBytes;
    for (auto &item : mappings) {
        if (item.bytes) {
            const uint32_t end = item.offset + item.bytes;
            if (end > cursor) cursor = end;
        } else if (!available) available = &item;
    }
    if (!available || bytes > UkeFastRpcDmaBytes - cursor) return ENOMEM;
    bzero(uke_fastrpc_dma_base(index) + cursor, bytes);
    *available = {0, cursor, bytes};
    const struct { uint32_t pid, flags; uint64_t hint; uint32_t listBytes, pad; } request =
        {kPid[index], addPages, 0, 16, 0};
    const uint64_t page[] = {uke_fastrpc_dma_address(index, cursor), bytes};
    const UkeFastRpcIn inputs[] = {{&request, sizeof request}, {page, sizeof page}};
    uint64_t address = 0;
    UkeFastRpcOut outputs[] = {{&address, sizeof address}};
    const int rc = invoke(nullptr, pd, UKE_FASTRPC_INIT_HANDLE, UKE_FASTRPC_SCALAR(4, 2, 1), inputs, outputs);
    if (rc || !address) {
        // Keep pages reserved when the DSP could still have completed the map.
        if (rc > 0) *available = {};
        return EIO;
    }
    available->remote = address;
    *apToken = cursor;
    *dspVa = address;
    return 0;
}

int unmapPages(void *, unsigned pd, uint64_t address, size_t length)
{
    if (!address || !length || length > UkeFastRpcDmaBytes) return EINVAL;
    const unsigned index = domain(pd);
    const uint32_t bytes = (uint32_t(length) + UkeFastRpcDmaPage - 1) & ~(UkeFastRpcDmaPage - 1);
    for (auto &item : gSessions[index].mapped) {
        if (item.remote != address || item.bytes != bytes) continue;
        const struct { uint32_t pid, pad; uint64_t addr, bytes; } request = {kPid[index], 0, address, bytes};
        const UkeFastRpcIn input = {&request, sizeof request};
        if (invoke(nullptr, pd, UKE_FASTRPC_INIT_HANDLE, UKE_FASTRPC_SCALAR(5, 1, 0), &input, nullptr))
            return EIO;
        item = {};
        return 0;
    }
    return ENOENT;
}

void worker(void *arg, wait_result_t)
{
    auto &session = *static_cast<Session *>(arg);
    const unsigned index = session.index;
    const bool sensorListener = index != 0;
    const unsigned pd = index ? UKE_FASTRPC_SENSORS_PD : UKE_FASTRPC_ROOT_PD;
    thread_set_thread_name(current_thread(), index ? "uke-ssc-files" : "uke-adsp-files");
    unsigned attempts = 0;
    uint64_t retryAt = 0;
    for (;;) {
        IOLockLock(gLock);
        for (;;) {
            const bool newSession = session.epoch != gEpoch ||
                (index && session.sensorGeneration != gSensorGeneration);
            const bool sensorStable = !sensorListener || !gSensorStableDeadline ||
                mach_absolute_time() >= gSensorStableDeadline;
            if (gUp && !session.invocation.ticket &&
                (!sensorListener || (gSensorUp && gRootReady && sensorStable)) &&
                (newSession || sensorListener)) {
                if (newSession) {
                    session.epoch = gEpoch;
                    session.sensorGeneration = gSensorGeneration;
                    attempts = 0;
                    retryAt = 0;
                }
                if (!retryAt || mach_absolute_time() >= retryAt) break;
                IOLockSleepDeadline(gLock, &gUp, retryAt, THREAD_UNINT);
            } else if (sensorListener && gUp && gSensorUp && gRootReady &&
                       gSensorStableDeadline && mach_absolute_time() < gSensorStableDeadline) {
                IOLockSleepDeadline(gLock, &gUp, gSensorStableDeadline, THREAD_UNINT);
            } else {
                IOLockSleep(gLock, &gUp, THREAD_UNINT);
            }
        }
        const bool named = index && gNamedSensorAttach;
        IOLockUnlock(gLock);

        bool nameSupported = false;
        if (!index) {
            // Qualcomm DSP utilities return attributes 1 through 255; slot 0
            // is maintained by the host. Legacy firmware keeps method 0.
            uint32_t attributes[kDspAttributeCount] = {};
            const UkeFastRpcIn in = {&kDspAttributeCount, sizeof(kDspAttributeCount)};
            UkeFastRpcOut out = {attributes, sizeof(attributes)};
            const int rc = invoke(nullptr, pd, kDspUtilitiesHandle,
                UKE_FASTRPC_SCALAR(0, 1, 1), &in, &out);
            nameSupported = !rc && attributes[kDaemonNameSupport - 1];
            IOLog("UKE FastRPC: DSP capabilities rc=%08x named_sensor_attach=%u\n",
                  static_cast<unsigned>(rc), unsigned(nameSupported));
        }
        ++attempts;
        int result = uke_fastrpc_listener_start(gFiles, pd, kPid[index], named);
        IOLog("UKE FastRPC: listener pd=%u epoch=%u start=%d attempt=%u named=%u\n",
              pd, session.epoch, result, attempts, unsigned(named));
        if (!index && !result) {
            IOLockLock(gLock);
            if (connected(session)) {
                gNamedSensorAttach = nameSupported;
                gRootReady = true;
                IOLockWakeup(gLock, &gUp, false);
            }
            IOLockUnlock(gLock);
        }
        while (!result) result = uke_fastrpc_listener_next(gFiles, pd);
        if (!index) {
            IOLockLock(gLock);
            gRootReady = false;
            IOLockUnlock(gLock);
        }
        IOLog("UKE FastRPC: listener pd=%u ended status=%d\n", pd, result);
        uke_fastrpc_listener_release(gFiles, pd, kPid[index]);
        clock_interval_to_deadline(kSensorRetryMs, kMillisecondScale, &retryAt);
    }
}
}

extern "C" void uke_fastrpc_sensor_pd_state(bool up)
{
    if (!gLock) return;
    IOLockLock(gLock);
    if (gSensorUp != up) {
        gSensorUp = up;
        ++gSensorGeneration;
        if (up)
            clock_interval_to_deadline(kSensorStableUpMs, kMillisecondScale, &gSensorStableDeadline);
        else
            gSensorStableDeadline = 0;
        if (!up) disconnect(gSessions[1].invocation);
        IOLockWakeup(gLock, &gUp, false);
    }
    IOLockUnlock(gLock);
}

extern "C" bool uke_fastrpc_start(uint32_t soc, uint32_t platformVersion)
{
    if (!uke_ssc_assets_get() || !uke_fastrpc_dma_prepare()) {
        IOLog("UKE FastRPC: DMA setup unavailable\n");
        return false;
    }
    gLock = IOLockAlloc();
    gFileLock = IOLockAlloc();
    if (!gLock || !gFileLock) return false;
    snprintf(gSocId, sizeof gSocId, "%u\n", soc);
    snprintf(gPlatformVersion, sizeof gPlatformVersion, "%u\n", platformVersion);
    uke_fastrpc_init(&gCore);
    const UkeFastRpcFileOps ops = {nullptr, invoke, asset, directory, allocate, deallocate, lockFiles,
        unlockFiles, mapPages, unmapPages};
    gFiles = uke_fastrpc_files_init(&ops);
    if (!gFiles) return false;
    uke_ssc_seed_factory_registry(gFiles);
    const ShengAdspClient client = {state, receive};
    gChannel = sheng_adsp_channel("fastrpcglink-apps-dsp", 0x64, 8, true, &client, nullptr);
    if (!gChannel) return false;
    for (unsigned i = 0; i < kDomains; ++i) {
        auto &session = gSessions[i];
        session.index = i;
        thread_t thread;
        if (kernel_thread_start(worker, &session, &thread) != KERN_SUCCESS) return false;
        thread_deallocate(thread);
    }
    return true;
}
