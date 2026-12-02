/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include "../UkeSscPersist.h"
#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

typedef struct {
    int fd;
    uint64_t bytes;
    bool dirty;
} Fixture;

static int image_read(void *context, uint64_t at, void *dst, size_t size)
{
    Fixture *f = context;
    assert(at <= f->bytes && size <= f->bytes - at);
    if (pread(f->fd, dst, size, (off_t)at) != (ssize_t)size)
        return EIO;
    /* The journal recovery bit is set while an ext4 volume is active. */
    if (f->dirty && at <= 1120 && size > 1120 - at)
        ((uint8_t *)dst)[1120 - at] |= 4;
    return 0;
}

static void check_stock(UkeSscPersist *fs)
{
    UkeSscPersistFile f;
    assert(!uke_ssc_persist_lookup(fs, false, "sns_reg_version", &f));
    assert(f.size > 0 && f.size < 256);
    char version[256];
    assert(!uke_ssc_persist_read(fs, &f, 0, version, f.size));
    unsigned entries = 0;
    char name[UKE_SSC_PERSIST_NAME_SIZE];
    uint64_t pos = 0;
    while (!uke_ssc_persist_next(fs, true, &pos, name, &f)) {
        entries++;
        if (f.size) {
            char byte;
            assert(!uke_ssc_persist_read(fs, &f, f.size - 1, &byte, 1));
        }
    }
    assert(entries > 0);
    printf("companion factory ext4: %u nested files read\n", entries);
}

static void check_image(UkeSscPersist *fs, bool legacy, const char *expected_path)
{
    UkeSscPersistFile f;
    uint8_t scratch[2048], expected[2048];
    assert(!uke_ssc_persist_lookup(fs, false, "sns_reg_version", &f));
    assert(f.size == 9 && !uke_ssc_persist_read(fs, &f, 0, scratch, f.size));
    assert(!memcmp(scratch, "factory\n!", 9));
    assert(uke_ssc_persist_read(fs, &f, 9, scratch, 1) == EINVAL);
    assert(uke_ssc_persist_lookup(fs, false, "registry", &f) == ENOENT);
    assert(uke_ssc_persist_lookup(fs, true, "../sns_reg_version", &f) == EINVAL);
    assert(uke_ssc_persist_lookup(fs, true, "escape", &f) == ENOENT);
    assert(uke_ssc_persist_lookup(fs, true, "foreign", &f) == ENOENT);

    assert(!uke_ssc_persist_lookup(fs, true, "gyro.cal", &f));
    int expected_fd = open(expected_path, O_RDONLY);
    assert(expected_fd >= 0);
    for (uint64_t at = 0; at < f.size;) {
        size_t chunk = f.size - at > 1213 ? 1213 : f.size - at;
        assert(!uke_ssc_persist_read(fs, &f, at, scratch, chunk));
        assert(pread(expected_fd, expected, chunk, (off_t)at) == (ssize_t)chunk);
        assert(!memcmp(scratch, expected, chunk));
        at += chunk;
    }
    close(expected_fd);
    assert(f.size == UKE_SSC_PERSIST_FILE_MAX);

    char name[UKE_SSC_PERSIST_NAME_SIZE];
    uint64_t cursor = 0;
    unsigned file_count = 0;
    int status;
    while (!(status = uke_ssc_persist_next(fs, true, &cursor, name, &f))) {
        assert(!strcmp(name, "gyro.cal") || (!legacy && !strcmp(name, "fragmented")));
        ++file_count;
    }
    assert(status == ENOENT && file_count == (legacy ? 1u : 2u));
    if (!legacy) {
        assert(!uke_ssc_persist_lookup(fs, true, "fragmented", &f));
        assert(f.size == 192 * 1024);
        for (uint64_t at = 0; at < f.size; at += sizeof(scratch)) {
            memset(scratch, 0xa5, sizeof(scratch));
            assert(!uke_ssc_persist_read(fs, &f, at, scratch, sizeof(scratch)));
            for (unsigned i = 0; i < sizeof(scratch); ++i)
                assert(!scratch[i]);
        }
    }
}

int main(int argc, char **argv)
{
    assert(argc == 3 || argc == 4);
    Fixture image = {.fd = open(argv[1], O_RDONLY)};
    struct stat st;
    assert(image.fd >= 0 && !fstat(image.fd, &st) && st.st_size > 0);
    image.bytes = (uint64_t)st.st_size;
    UkeSscPersist fs;
    assert(!uke_ssc_persist_open(&fs, image_read, &image, image.bytes));
    if (!strcmp(argv[2], "stock")) {
        check_stock(&fs);
    } else {
        assert(argc == 4);
        check_image(&fs, !strcmp(argv[2], "legacy"), argv[3]);
        assert(uke_ssc_persist_open(&fs, image_read, &image, image.bytes - 1024) == EINVAL);
        image.dirty = true;
        assert(uke_ssc_persist_open(&fs, image_read, &image, image.bytes) == EBUSY);
        puts("uke persist read-only ext4 fixture passed");
    }
    close(image.fd);
}
