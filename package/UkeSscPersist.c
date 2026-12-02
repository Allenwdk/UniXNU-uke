/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Read-only ext4 on-disk subset, following Linux fs/ext4/ext4.h and
 * ext4_extents.h at MiCode uke-v-oss 5712080a4b0c0b1a879e6d145c601c649ddaddfd.
 * Our callers need only plain files in the two known factory registry directories.
 */
#include "UkeSscPersist.h"
#ifdef KERNEL
#include <libkern/libkern.h>
#include <sys/errno.h>
#else
#include <errno.h>
#include <string.h>
#endif

enum {
    kSuperOffset = 1024, kSuperSize = 1024, kMagic = 0xef53, kRootInode = 2,
    kFiletype = 0x2, kRecover = 0x4, kExtents = 0x40, k64Bit = 0x80,
    kFlexBg = 0x200, kEaInode = 0x400, kCsumSeed = 0x2000, kLargeDir = 0x4000,
    kInlineData = 0x8000, kEncrypt = 0x10000, kCaseFold = 0x20000,
    kOrphans = 0x10000, kBigAlloc = 0x200,
    kTypeMask = 0170000, kRegular = 0100000, kDirectory = 0040000,
    kFlagExtents = 0x80000,
    kFlagForbidden = 0x4 | 0x200 | 0x800 | 0x100000 | 0x200000 | 0x10000000 | 0x40000000,
    kDirectoryMax = 1024 * 1024, kMaxDepth = 5, kExtentMagic = 0xf30a,
};

static uint32_t le(const uint8_t *p, unsigned size)
{
    uint32_t value = 0;
    for (unsigned i = 0; i < size; ++i)
        value |= (uint32_t)p[i] << (8 * i);
    return value;
}

static bool is_block(const UkeSscPersist *fs, uint64_t block)
{
    return block && block >= fs->first_data && block < fs->blocks;
}

static int read_at(const UkeSscPersist *fs, uint64_t at, void *dst, size_t n)
{
    if (at > fs->partition_size || n > fs->partition_size - at)
        return EINVAL;
    return fs->read(fs->context, at, dst, n);
}

static int cache_block(UkeSscPersist *fs, uint64_t block)
{
    if (!is_block(fs, block))
        return EINVAL;
    if (fs->cached_block == block)
        return 0;
    fs->cached_block = 0;
    int error = read_at(fs, block * fs->block_size, fs->scratch, fs->block_size);
    if (!error)
        fs->cached_block = block;
    return error;
}

static int load_inode(UkeSscPersist *fs, uint32_t number, UkeSscPersistInode *out)
{
    if (!number || number > fs->inodes)
        return EINVAL;
    uint64_t group = (number - 1) / fs->inodes_per_group;
    uint32_t local = (number - 1) % fs->inodes_per_group;
    if (group >= fs->groups)
        return EINVAL;
    uint8_t descriptor[64], inode[128];
    uint64_t desc_at = (uint64_t)(fs->first_data + 1) * fs->block_size + group * fs->descriptor_size;
    int error = read_at(fs, desc_at, descriptor, fs->descriptor_size);
    if (error)
        return error;
    if (le(descriptor + 18, 2) & 1)
        return EINVAL; /* An uninitialized group cannot contain a live inode. */
    uint64_t table = le(descriptor + 8, 4);
    uint64_t bitmap = le(descriptor + 4, 4);
    if (fs->incompat & k64Bit) {
        table |= (uint64_t)le(descriptor + 40, 4) << 32;
        bitmap |= (uint64_t)le(descriptor + 36, 4) << 32;
    }
    if (!is_block(fs, table) || !is_block(fs, bitmap))
        return EINVAL;
    uint8_t allocated;
    error = read_at(fs, bitmap * fs->block_size + local / 8, &allocated, 1);
    if (error)
        return error;
    if (!(allocated & (1u << (local % 8))))
        return ENOENT;
    const uint64_t table_at = table * fs->block_size;
    const uint64_t relative = (uint64_t)local * fs->inode_size;
    const uint64_t limit = fs->blocks * fs->block_size;
    if (relative > limit - table_at || fs->inode_size > limit - table_at - relative)
        return EINVAL;
    error = read_at(fs, table_at + relative, inode, sizeof(inode));
    if (error)
        return error;
    if (le(inode + 20, 4) || !le(inode + 26, 2))
        return ENOENT;
    out->mode = (uint16_t)le(inode, 2) & kTypeMask;
    out->flags = le(inode + 32, 4);
    out->size = le(inode + 4, 4);
    if (out->mode == kRegular || (fs->incompat & kLargeDir))
        out->size |= (uint64_t)le(inode + 108, 4) << 32;
    memcpy(out->block_map, inode + 40, sizeof(out->block_map));
    return 0;
}

static int extent_block(UkeSscPersist *fs, const UkeSscPersistInode *inode,
                         uint32_t logical, uint64_t *physical)
{
    const uint8_t *node = inode->block_map;
    size_t node_size = sizeof(inode->block_map);
    unsigned depth = le(node + 6, 2);
    if (depth > kMaxDepth)
        return EINVAL;
    uint64_t lower = 0, upper = UINT64_C(1) << 32;
    *physical = 0;
    for (;;) {
        const unsigned count = le(node + 2, 2);
        const unsigned limit = le(node + 4, 2);
        if (le(node, 2) != kExtentMagic || le(node + 6, 2) != depth ||
            !limit || limit > (node_size - 12) / 12 || count > limit || (depth && !count))
            return EINVAL;
        uint64_t selected = 0, next_lower = lower, next_upper = upper, end = lower;
        for (unsigned i = 0; i < count; ++i) {
            const uint8_t *record = node + 12 + i * 12;
            const uint64_t start = le(record, 4);
            if (start < end || start >= upper)
                return EINVAL;
            if (depth) {
                const uint64_t block = le(record + 4, 4) | ((uint64_t)le(record + 8, 2) << 32);
                if (!is_block(fs, block))
                    return EINVAL;
                end = start + 1;
                if (logical >= start) {
                    selected = block;
                    next_lower = start;
                } else if (start < next_upper) {
                    next_upper = start;
                }
                continue;
            }
            const uint32_t encoded = le(record + 4, 2);
            const bool unwritten = encoded > 32768;
            const uint32_t run = unwritten ? encoded - 32768 : encoded;
            const uint64_t block = le(record + 8, 4) | ((uint64_t)le(record + 6, 2) << 32);
            end = start + run;
            if (!run || end > upper || !is_block(fs, block) || run > fs->blocks - block)
                return EINVAL;
            if (!unwritten && logical >= start && logical < end)
                *physical = block + logical - start;
        }
        if (!depth || !selected)
            return 0;
        const int error = cache_block(fs, selected);
        if (error)
            return error;
        node = fs->scratch;
        node_size = fs->block_size;
        lower = next_lower;
        upper = next_upper;
        --depth;
    }
}

static int plain_block(UkeSscPersist *fs, const UkeSscPersistInode *inode,
                        uint32_t logical, uint64_t *physical)
{
    const uint32_t fanout = fs->block_size / 4;
    uint32_t base = logical;
    uint64_t block;
    if (base < 12) {
        block = le(inode->block_map + base * 4, 4);
    } else {
        base -= 12;
        uint32_t span = 1;
        unsigned level = 1;
        while (level <= 3 && base / span >= fanout) {
            if (level == 3)
                return EINVAL;
            base -= span * fanout;
            span *= fanout;
            ++level;
        }
        block = le(inode->block_map + (11 + level) * 4, 4);
        while (level-- && block) {
            const int error = cache_block(fs, block);
            if (error)
                return error;
            block = le(fs->scratch + (base / span) * 4, 4);
            base %= span;
            span /= fanout;
        }
    }
    if (block && !is_block(fs, block))
        return EINVAL;
    *physical = block;
    return 0;
}

static int map_block(UkeSscPersist *fs, const UkeSscPersistInode *inode,
                      uint32_t logical, uint64_t *physical)
{
    if (inode->flags & kFlagExtents) {
        if (!(fs->incompat & kExtents))
            return EINVAL;
        return extent_block(fs, inode, logical, physical);
    }
    return plain_block(fs, inode, logical, physical);
}

static bool component(const char *p, size_t n)
{
    if (!n || n >= UKE_SSC_PERSIST_NAME_SIZE || (p[0] == '.' &&
        (n == 1 || (n == 2 && p[1] == '.'))))
        return false;
    for (size_t i = 0; i < n; ++i)
        if ((unsigned char)p[i] < 0x20 || (unsigned char)p[i] > 0x7e ||
            p[i] == '/' || p[i] == '\\')
            return false;
    return true;
}

typedef struct {
    uint32_t inode;
    uint8_t type;
    char name[UKE_SSC_PERSIST_NAME_SIZE];
} Entry;

static int dir_next(UkeSscPersist *fs, const UkeSscPersistInode *dir, uint64_t *cursor, Entry *entry)
{
    if (!dir->size || dir->size > kDirectoryMax || dir->size % fs->block_size ||
        *cursor > dir->size || (*cursor & 3))
        return EINVAL;
    uint64_t at = *cursor;
    while (at < dir->size) {
        uint32_t offset = (uint32_t)(at % fs->block_size);
        uint32_t left = fs->block_size - offset;
        uint64_t block;
        int error = map_block(fs, dir, (uint32_t)(at / fs->block_size), &block);
        if (error)
            return error;
        if (!block || left < 8)
            return EINVAL;
        error = cache_block(fs, block);
        if (error)
            return error;
        const uint8_t *record = fs->scratch + offset;
        const uint32_t ino = le(record, 4);
        const unsigned bytes = le(record + 4, 2);
        const unsigned len = fs->incompat & kFiletype ? record[6] : le(record + 6, 2);
        if (bytes < 8 || bytes > left || (bytes & 3) || (ino &&
            (ino > fs->inodes || !len || len >= sizeof(entry->name) || len > bytes - 8)))
            return EINVAL;
        at += bytes;
        /* Deleted entries, htree internal nodes and checksum tails use inode 0. */
        if (!ino || !component((const char *)record + 8, len))
            continue;
        entry->inode = ino;
        entry->type = fs->incompat & kFiletype ? record[7] : 0;
        memcpy(entry->name, record + 8, len);
        entry->name[len] = 0;
        *cursor = at;
        return 0;
    }
    *cursor = at;
    return ENOENT;
}

static int find(UkeSscPersist *fs, const UkeSscPersistInode *dir, const char *name,
                 UkeSscPersistInode *inode, uint32_t *number)
{
    Entry entry;
    uint64_t cursor = 0;
    int error;
    while (!(error = dir_next(fs, dir, &cursor, &entry))) {
        if (strcmp(entry.name, name))
            continue;
        error = load_inode(fs, entry.inode, inode);
        if (!error && number)
            *number = entry.inode;
        return error;
    }
    return error;
}

static bool plain_dir(const UkeSscPersist *fs, const UkeSscPersistInode *dir)
{
    return dir->mode == kDirectory && !(dir->flags & kFlagForbidden) &&
        dir->size && dir->size <= kDirectoryMax && !(dir->size % fs->block_size);
}

int uke_ssc_persist_open(UkeSscPersist *fs, UkeSscPersistRead read, void *context,
                         uint64_t partition_size)
{
    if (!fs || !read)
        return EINVAL;
    memset(fs, 0, sizeof(*fs));
    fs->read = read;
    fs->context = context;
    fs->partition_size = partition_size;
    uint8_t super[kSuperSize];
    int error = read_at(fs, kSuperOffset, super, sizeof(super));
    if (error)
        return error;
    const uint32_t revision = le(super + 76, 4);
    const uint32_t log_size = le(super + 24, 4);
    if (le(super + 56, 2) != kMagic || revision > 1 || log_size > 2 ||
        le(super + 28, 4) != log_size)
        return EINVAL;
    fs->incompat = le(super + 96, 4);
    const uint32_t ro_compat = le(super + 100, 4);
    if (le(super + 58, 2) != 1 || (fs->incompat & kRecover) ||
        (ro_compat & kOrphans) || le(super + 232, 4))
        return EBUSY;
    const uint32_t supported = kFiletype | kExtents | k64Bit | kFlexBg | kEaInode |
        kCsumSeed | kLargeDir | kInlineData | kEncrypt | kCaseFold;
    if ((fs->incompat & ~supported) || (ro_compat & kBigAlloc))
        return ENOTSUP;

    fs->block_size = 1024u << log_size;
    fs->first_data = le(super + 20, 4);
    fs->blocks = le(super + 4, 4);
    fs->inodes = le(super, 4);
    fs->inodes_per_group = le(super + 40, 4);
    fs->inode_size = revision ? le(super + 88, 2) : 128;
    fs->descriptor_size = 32;
    if (fs->incompat & k64Bit) {
        fs->blocks |= (uint64_t)le(super + 336, 4) << 32;
        fs->descriptor_size = le(super + 254, 2);
        if (fs->descriptor_size != 64)
            return ENOTSUP;
    }
    const uint32_t group_blocks = le(super + 32, 4);
    if (fs->first_data != (log_size == 0 ? 1u : 0u) ||
        fs->blocks <= fs->first_data + 2 || fs->blocks > partition_size / fs->block_size ||
        !group_blocks || group_blocks > fs->block_size * 8 ||
        !fs->inodes_per_group || fs->inodes_per_group > fs->block_size * 8 ||
        fs->inode_size < 128 || fs->inode_size > fs->block_size ||
        (fs->inode_size & (fs->inode_size - 1)) || fs->inodes < kRootInode)
        return EINVAL;
    const uint64_t usable = fs->blocks - fs->first_data;
    fs->groups = (usable - 1) / group_blocks + 1;
    if ((fs->inodes - 1) / fs->inodes_per_group >= fs->groups ||
        fs->groups > (fs->blocks - fs->first_data - 1) * fs->block_size / fs->descriptor_size)
        return EINVAL;

    UkeSscPersistInode root, sensors;
    error = load_inode(fs, kRootInode, &root);
    if (error)
        return error;
    if (!plain_dir(fs, &root))
        return ENOTDIR;
    error = find(fs, &root, "sensors", &sensors, NULL);
    if (error)
        return error;
    if (!plain_dir(fs, &sensors))
        return ENOTDIR;
    error = find(fs, &sensors, "registry", &fs->registry, NULL);
    if (error)
        return error;
    if (!plain_dir(fs, &fs->registry))
        return ENOTDIR;
    error = find(fs, &fs->registry, "registry", &fs->nested, NULL);
    if (!error) {
        if (!plain_dir(fs, &fs->nested))
            return ENOTDIR;
        fs->have_nested = true;
    } else if (error != ENOENT) {
        return error;
    }
    fs->open = true;
    return 0;
}

int uke_ssc_persist_lookup(UkeSscPersist *fs, bool nested, const char *name,
                           UkeSscPersistFile *file)
{
    if (!fs || !fs->open || !name || !file ||
        !component(name, strnlen(name, UKE_SSC_PERSIST_NAME_SIZE)))
        return EINVAL;
    if (nested && !fs->have_nested)
        return ENOENT;
    UkeSscPersistInode inode;
    uint32_t number;
    int error = find(fs, nested ? &fs->nested : &fs->registry, name, &inode, &number);
    if (error)
        return error;
    if (inode.mode != kRegular || (inode.flags & kFlagForbidden))
        return ENOENT;
    if (inode.size > UKE_SSC_PERSIST_FILE_MAX)
        return EFBIG;
    *file = (UkeSscPersistFile){number, inode.size};
    return 0;
}

int uke_ssc_persist_next(UkeSscPersist *fs, bool nested, uint64_t *cursor,
                         char name[UKE_SSC_PERSIST_NAME_SIZE], UkeSscPersistFile *file)
{
    if (!fs || !fs->open || !cursor || !name || !file)
        return EINVAL;
    if (nested && !fs->have_nested)
        return ENOENT;
    const UkeSscPersistInode *dir = nested ? &fs->nested : &fs->registry;
    Entry entry;
    int error;
    while (!(error = dir_next(fs, dir, cursor, &entry))) {
        if (entry.type && entry.type != 1)
            continue;
        UkeSscPersistInode inode;
        error = load_inode(fs, entry.inode, &inode);
        if (error)
            return error;
        if (inode.mode == kRegular && !(inode.flags & kFlagForbidden) &&
            inode.size <= UKE_SSC_PERSIST_FILE_MAX) {
            memcpy(name, entry.name, strlen(entry.name) + 1);
            *file = (UkeSscPersistFile){entry.inode, inode.size};
            return 0;
        }
    }
    return error;
}

int uke_ssc_persist_read(UkeSscPersist *fs, const UkeSscPersistFile *file,
                         uint64_t offset, void *dst, size_t wanted)
{
    if (!fs || !fs->open || !file || (!dst && wanted) || file->size > UKE_SSC_PERSIST_FILE_MAX ||
        offset > file->size || wanted > file->size - offset)
        return EINVAL;
    UkeSscPersistInode inode;
    int error = load_inode(fs, file->inode, &inode);
    if (error)
        return error;
    if (inode.mode != kRegular || (inode.flags & kFlagForbidden) || inode.size != file->size)
        return EINVAL;
    uint8_t *out = dst;
    while (wanted) {
        const uint32_t within = (uint32_t)(offset % fs->block_size);
        size_t take = fs->block_size - within;
        if (take > wanted)
            take = wanted;
        uint64_t block;
        error = map_block(fs, &inode, (uint32_t)(offset / fs->block_size), &block);
        if (error)
            return error;
        if (!block) {
            memset(out, 0, take);
        } else {
            error = read_at(fs, block * fs->block_size + within, out, take);
            if (error)
                return error;
        }
        offset += take;
        out += take;
        wanted -= take;
    }
    return 0;
}
