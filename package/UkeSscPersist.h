/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#ifndef UKE_SSC_PERSIST_H
#define UKE_SSC_PERSIST_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

enum { UKE_SSC_PERSIST_NAME_SIZE = 256, UKE_SSC_PERSIST_FILE_MAX = 256 * 1024 };

/* Byte-addressed, partition-relative exact read. Returns zero or positive errno. */
typedef int (*UkeSscPersistRead)(void *context, uint64_t offset, void *dst, size_t size);

typedef struct {
    uint32_t inode;
    uint64_t size;
} UkeSscPersistFile;

typedef struct {
    uint64_t size;
    uint16_t mode;
    uint32_t flags;
    uint8_t block_map[60];
} UkeSscPersistInode;

typedef struct {
    UkeSscPersistRead read;
    void *context;
    uint64_t blocks, groups, partition_size, cached_block;
    uint32_t inodes, block_size, first_data, inodes_per_group, inode_size, descriptor_size;
    uint32_t incompat;
    bool open, have_nested;
    UkeSscPersistInode registry, nested;
    uint8_t scratch[4096];
} UkeSscPersist;

/* Call on a serialized worker. Only /sensors/registry and its known registry
 * subdirectory are exposed. Nested=false selects the outer directory. */
int uke_ssc_persist_open(UkeSscPersist *fs, UkeSscPersistRead read, void *context,
                         uint64_t partition_size);
int uke_ssc_persist_lookup(UkeSscPersist *fs, bool nested, const char *name,
                           UkeSscPersistFile *file);
/* Start a fresh cursor at zero. ENOENT marks the end. Only files are listed. */
int uke_ssc_persist_next(UkeSscPersist *fs, bool nested, uint64_t *cursor,
                         char name[UKE_SSC_PERSIST_NAME_SIZE], UkeSscPersistFile *file);
/* file must be a token returned by this filesystem's lookup or iteration. */
int uke_ssc_persist_read(UkeSscPersist *fs, const UkeSscPersistFile *file,
                         uint64_t offset, void *dst, size_t size);

#ifdef __cplusplus
}
#endif

#endif
