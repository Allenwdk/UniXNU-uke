/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include "UkeSscOemAssets.h"

#ifdef KERNEL
#include <libkern/libkern.h>
#else
#include <string.h>
#endif

enum {
    kHeaderBytes = 16, kEntryBytes = 112, kPathBytes = 104, kMaxEntries = 256,
    kTableAlignment = 4096, kDataAlignment = 8,
};

static uint32_t read32(const uint8_t *bytes)
{
    return (uint32_t)bytes[0] | (uint32_t)bytes[1] << 8 |
           (uint32_t)bytes[2] << 16 | (uint32_t)bytes[3] << 24;
}

static bool validPath(const uint8_t *path)
{
    if (*path != '/') return false;
    for (size_t start = 1, i = 1; i < kPathBytes; ++i) {
        const uint8_t c = path[i];
        if (!c || c == '/') {
            const size_t length = i - start;
            if (!length || (path[start] == '.' &&
                (length == 1 || (length == 2 && path[start + 1] == '.')))) return false;
            if (!c) {
                while (++i < kPathBytes) if (path[i]) return false;
                return true;
            }
            start = i + 1;
        } else if ((c < 'a' || c > 'z') && (c < 'A' || c > 'Z') &&
                   (c < '0' || c > '9') && c != '.' && c != '_' && c != '-') {
            return false;
        }
    }
    return false;
}

bool uke_ssc_oem_init(UkeSscOemAssets *out, const void *base, size_t size)
{
    const uint8_t *data = base;
    if (!out || !data || size < kHeaderBytes || size > UINT32_MAX ||
        memcmp(data, "UKESSC01", 8) || read32(data + 12) != size) return false;
    const uint32_t count = read32(data + 8);
    if (!count || count > kMaxEntries) return false;
    const size_t tableSize = kHeaderBytes + (size_t)count * kEntryBytes;
    size_t end = (tableSize + kTableAlignment - 1) & ~(kTableAlignment - 1u);
    if (end >= size) return false;

    const char *previous = NULL;
    for (uint32_t i = 0; i < count; ++i) {
        const uint8_t *entry = data + kHeaderBytes + i * kEntryBytes;
        const size_t offset = read32(entry + kPathBytes);
        const size_t length = read32(entry + kPathBytes + 4);
        if (!validPath(entry) || (previous && strcmp(previous, (const char *)entry) >= 0) ||
            offset < end || offset > size || offset % kDataAlignment || !length || length > size - offset)
            return false;
        previous = (const char *)entry;
        end = offset + length;
    }
    if (end != size) return false;
    *out = (UkeSscOemAssets){data, count};
    return true;
}

bool uke_ssc_oem_at(const UkeSscOemAssets *assets, uint32_t index, const char **path,
                    const uint8_t **bytes, uint32_t *length)
{
    if (!assets || !assets->base || index >= assets->count || !path || !bytes || !length) return false;
    const uint8_t *entry = assets->base + kHeaderBytes + index * kEntryBytes;
    *path = (const char *)entry;
    *bytes = assets->base + read32(entry + kPathBytes);
    *length = read32(entry + kPathBytes + 4);
    return true;
}

bool uke_ssc_oem_find(const UkeSscOemAssets *assets, const char *path, const uint8_t **bytes, uint32_t *length)
{
    if (!assets || !assets->base || !path || !bytes || !length) return false;
    uint32_t lo = 0, hi = assets->count;
    while (lo < hi) {
        const uint32_t index = lo + (hi - lo) / 2;
        const uint8_t *entry = assets->base + kHeaderBytes + index * kEntryBytes;
        const int comparison = strcmp(path, (const char *)entry);
        if (!comparison) {
            *bytes = assets->base + read32(entry + kPathBytes);
            *length = read32(entry + kPathBytes + 4);
            return true;
        }
        if (comparison < 0) hi = index;
        else lo = index + 1;
    }
    return false;
}
