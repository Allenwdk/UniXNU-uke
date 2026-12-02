/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include "UkeFastRpcFiles.h"
#include "UkeSscPersist.h"
#include <IOKit/IOLib.h>
#include <sys/errno.h>

extern "C" int native_ufs_part_find(const char *, uint32_t *, uint64_t *, uint64_t *);
extern "C" int native_ufs_part_read(uint32_t, uint64_t, uint32_t, void *);

namespace {
constexpr uint32_t kBlock = 4096;
constexpr unsigned kMaxFiles = 384;
struct Source {
    uint32_t lun;
    uint64_t first, cached;
    uint8_t sector[kBlock];
    UkeSscPersist filesystem;
};

int read(void *context, uint64_t offset, void *result, size_t bytes)
{
    auto &source = *static_cast<Source *>(context);
    auto *out = static_cast<uint8_t *>(result);
    while (bytes) {
        const uint64_t block = offset / kBlock;
        if (block != source.cached) {
            source.cached = UINT64_MAX;
            if (!native_ufs_part_read(source.lun, source.first + block, 1, source.sector)) return EIO;
            source.cached = block;
        }
        const size_t within = offset % kBlock, available = kBlock - within;
        const size_t count = bytes < available ? bytes : available;
        memcpy(out, source.sector + within, count);
        out += count;
        bytes -= count;
        offset += count;
    }
    return 0;
}
}

void uke_ssc_seed_factory_registry(UkeFastRpcFiles *files)
{
    auto *source = IOMallocType(Source);
    if (!source) return;
    source->cached = UINT64_MAX;
    uint64_t blocks = 0;
    int status = ENOENT;
    unsigned seeded = 0;
    if (native_ufs_part_find("persist", &source->lun, &source->first, &blocks) &&
        blocks && blocks <= UINT64_MAX / kBlock && source->first <= UINT64_MAX - blocks) {
        status = uke_ssc_persist_open(&source->filesystem, read, source, blocks * kBlock);
        for (unsigned level = 0; !status && level < 2 && seeded < kMaxFiles; ++level) {
            uint64_t cursor = 0;
            for (unsigned examined = 0; examined < kMaxFiles && seeded < kMaxFiles; ++examined) {
                char name[UKE_SSC_PERSIST_NAME_SIZE], path[256];
                UkeSscPersistFile file;
                status = uke_ssc_persist_next(&source->filesystem, level != 0, &cursor, name, &file);
                if (status) {
                    if (status == ENOENT) status = 0;
                    break;
                }
                const int length = snprintf(path, sizeof path, "/persist/sensors/registry/%s%s",
                    level ? "registry/" : "", name);
                if (length < 0 || length >= int(sizeof path) || file.size > UKE_SSC_PERSIST_FILE_MAX)
                    continue;
                uint8_t *bytes = file.size ? static_cast<uint8_t *>(IOMallocData(file.size)) : nullptr;
                if (file.size && !bytes) { status = ENOMEM; break; }
                status = file.size ? uke_ssc_persist_read(&source->filesystem, &file, 0, bytes, file.size) : 0;
                if (!status) status = uke_fastrpc_files_seed(files, path, bytes, file.size);
                if (bytes) IOFreeData(bytes, file.size);
                if (!status) ++seeded;
                else if (status == EACCES || status == EEXIST) status = 0;
                else break;
            }
        }
    }
    IOFreeType(source, Source);
    IOLog("UKE SSC: factory registry RAM files=%u status=%d\n", seeded, status);
}
