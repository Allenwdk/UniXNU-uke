/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include "UkeSscOemAssets.h"
#include <IOKit/IODeviceTreeSupport.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <libkern/c++/OSData.h>
#include <libkern/crypto/sha2.h>

namespace {
constexpr uint32_t kBundleSize = 26024374;
constexpr uint8_t kBundleHash[32] = {
    0x1f, 0xe5, 0x8a, 0x80, 0x52, 0x00, 0x58, 0xb5, 0x67, 0xbc, 0x6c, 0xc8, 0xdf, 0xb0, 0x31, 0x69,
    0xbb, 0xad, 0x27, 0x0f, 0x8f, 0x95, 0xb5, 0xff, 0x02, 0x83, 0x58, 0x8f, 0x98, 0xe0, 0xd6, 0x95,
};
IOMemoryMap *gMapping;
UkeSscOemAssets gAssets;
}

extern "C" bool uke_ssc_assets_load()
{
    if (gMapping) return true;
    auto *entry = IORegistryEntry::fromPath("/chosen/memory-map", gIODTPlane);
    if (!entry) return false;
    auto *property = OSDynamicCast(OSData, entry->getProperty("SscAssets"));
    uint64_t extent[2] = {};
    if (property && property->getLength() == sizeof(extent))
        memcpy(extent, property->getBytesNoCopy(), sizeof(extent));
    entry->release();
    if (!extent[0] || (extent[0] & 4095) || extent[1] != kBundleSize ||
        extent[0] > UINT64_MAX - extent[1]) return false;

    auto *descriptor = IOMemoryDescriptor::withPhysicalAddress(extent[0], extent[1], kIODirectionIn);
    auto *mapping = descriptor ? descriptor->map(kIOMapAnywhere | kIOMapReadOnly) : nullptr;
    if (descriptor) descriptor->release();
    if (!mapping) return false;
    const void *bytes = reinterpret_cast<const void *>(mapping->getVirtualAddress());
    SHA256_CTX hash;
    uint8_t digest[32];
    SHA256_Init(&hash);
    SHA256_Update(&hash, bytes, kBundleSize);
    SHA256_Final(digest, &hash);
    if (memcmp(digest, kBundleHash, sizeof digest) || !uke_ssc_oem_init(&gAssets, bytes, kBundleSize)) {
        mapping->release();
        IOLog("UKE SSC: OEM sidecar rejected\n");
        return false;
    }
    gMapping = mapping;
    IOLog("UKE SSC: verified OS4.0.4.0.XOZCNXM sidecar files=%u bytes=%u\n", gAssets.count, kBundleSize);
    return true;
}

extern "C" const UkeSscOemAssets *uke_ssc_assets_get()
{
    return gMapping ? &gAssets : nullptr;
}
