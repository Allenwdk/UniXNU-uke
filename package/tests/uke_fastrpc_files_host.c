// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "../UkeFastRpcFiles.h"

#include <assert.h>
#include <errno.h>
#include <stdbool.h>
#include <stdlib.h>
#include <string.h>

#define S(method, in, out) ((uint32_t)(method) << 24 | (in) << 16 | (out) << 8)

static const char asset_contents[] = "original configuration";
static uint8_t incoming[1024], returned[1024];
static size_t request_size, reply_size;
static uint32_t handle, sc, status, serial;
static unsigned start_steps[3], fetches, maps, unmaps;
static bool locked, named_sensor_attach;

static uint32_t read32(const uint8_t *p)
{
    return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

static void word(uint8_t *p, uint32_t v)
{
    for (unsigned i = 0; i < 4; ++i)
        p[i] = (uint8_t)(v >> (i * 8));
}

static int invoke(void *opaque, unsigned pd, uint32_t h, uint32_t scalars,
                  const UkeFastRpcIn *in, UkeFastRpcOut *out)
{
    (void)opaque;
    assert(pd == 0 || pd == 2);
    assert(!locked);
    unsigned *step = &start_steps[pd];
    if (*step < 5) {
        switch ((*step)++) {
        case 0: {
            const bool named = pd == 2 && named_sensor_attach;
            assert(h == 1 && scalars == (named ? S(12, 2, 0) : S(0, 1, 0)));
            assert(in[0].length == (named ? 8 : 4) && read32(in[0].data) == 123 + pd);
            if (named) {
                assert(in[1].length == sizeof("adsprpcd") &&
                       read32((const uint8_t *)in[0].data + 4) == in[1].length);
                assert(!memcmp(in[1].data, "adsprpcd", in[1].length));
            }
            break;
        }
        case 1:
            assert(h == 0 && scalars == S(0, 2, 2) && out[0].length == 8);
            assert(!strcmp(in[1].data, "adsp_default_listener"));
            word(out[0].data, 42);
            break;
        case 2:
            assert(h == 42 && scalars == 0);
            break;
        case 3:
            assert(h == 0 && scalars == S(1, 1, 2) && !out[1].length);
            assert(read32(in[0].data) == 42);
            break;
        case 4:
            assert(h == 3 && scalars == S(3, 0, 0));
            break;
        }
        return 0;
    }
    if (h == 1 && scalars == S(1, 1, 0)) {
        *step = 0;
        return 0;
    }
    assert(h == 3);
    if (scalars == S(5, 1, 2)) {
        const uint8_t *prim = in[0].data;
        assert(read32(prim) == serial && read32(prim + 4) == 256 && read32(prim + 8) == request_size - 256);
        assert(out[1].length == request_size - 256);
        memcpy(out[1].data, incoming + 256, request_size - 256);
        word(out[0].data, (uint32_t)request_size);
        ++fetches;
        return 0;
    }
    assert(scalars == S(4, 2, 2) && out[0].length == 16 && out[1].length == 256);
    const uint8_t *prim = in[0].data;
    status = read32(prim + 4);
    reply_size = read32(prim + 8);
    assert(reply_size == in[1].length && reply_size <= sizeof(returned));
    if (reply_size)
        memcpy(returned, in[1].data, reply_size);
    uint8_t *result = out[0].data;
    word(result, ++serial);
    word(result + 4, handle);
    word(result + 8, sc);
    word(result + 12, (uint32_t)request_size);
    memcpy(out[1].data, incoming, request_size < 256 ? request_size : 256);
    return 0;
}

static int asset(void *opaque, const char *path, const uint8_t **data, size_t *length)
{
    (void)opaque;
    assert(locked);
    if (strcmp(path, "/odm/etc/sensors/config/sm7675_lsm6dso_0.json"))
        return ENOENT;
    *data = (const uint8_t *)asset_contents;
    *length = sizeof(asset_contents) - 1;
    return 0;
}

static int directory(void *opaque, const char *path, uint32_t index, char *name, size_t capacity)
{
    (void)opaque;
    assert(locked);
    static const char child[] = "sm7675_lsm6dso_0.json";
    if (index || strcmp(path, "/odm/etc/sensors/config"))
        return ENOENT;
    assert(capacity >= sizeof(child));
    memcpy(name, child, sizeof(child));
    return 0;
}

static void *allocate(void *opaque, size_t size) { (void)opaque; return malloc(size); }
static void deallocate(void *opaque, void *p, size_t size) { (void)opaque; (void)size; free(p); }
static void lock(void *opaque) { (void)opaque; assert(!locked); locked = true; }
static void unlock(void *opaque) { (void)opaque; assert(locked); locked = false; }

static int map(void *opaque, unsigned pd, int32_t heap, uint32_t flags, uint32_t dsp_flags,
               uint64_t hint, size_t size, uint64_t *token, uint64_t *va)
{
    (void)opaque;
    assert(pd == 2 && heap == -1 && flags == 4 && dsp_flags == 0x1000 && !hint && size == 4096 && !locked);
    *token = 0xabcdef;
    *va = UINT64_C(0x140000000);
    ++maps;
    return 0;
}

static int unmap(void *opaque, unsigned pd, uint64_t va, size_t size)
{
    (void)opaque;
    assert(pd == 2 && va == UINT64_C(0x140000000) && size == 4096 && !locked);
    ++unmaps;
    return 0;
}

static void prepare(uint32_t module, uint32_t scalars)
{
    handle = module;
    sc = scalars;
    request_size = 0;
}

static void field(const void *p, size_t n)
{
    word(incoming + request_size, (uint32_t)n);
    request_size += 4;
    if (n) {
        const size_t start = (request_size + 7) & ~(size_t)7;
        memset(incoming + request_size, 0, start - request_size);
        memcpy(incoming + start, p, n);
        request_size = start + n;
    }
}

static void output_size(uint32_t size)
{
    word(incoming + request_size, size);
    request_size += 4;
}

static void roundtrip(UkeFastRpcFiles *server, unsigned pd, uint32_t expected)
{
    assert(!uke_fastrpc_listener_next(server, pd));
    prepare(0, 0);
    assert(!uke_fastrpc_listener_next(server, pd));
    assert(status == expected);
}

static uint32_t open_file(UkeFastRpcFiles *server, unsigned pd, const char *name, const char *mode, uint32_t expected)
{
    uint8_t sizes[8];
    word(sizes, (uint32_t)strlen(name) + 1);
    word(sizes + 4, (uint32_t)strlen(mode) + 1);
    prepare(1, S(0, 3, 1));
    field(sizes, sizeof(sizes));
    field(name, strlen(name) + 1);
    field(mode, strlen(mode) + 1);
    output_size(4);
    roundtrip(server, pd, expected);
    return expected ? 0 : read32(returned + 8);
}

int main(void)
{
    const UkeFastRpcFileOps ops = {NULL, invoke, asset, directory, allocate, deallocate, lock, unlock, map, unmap};
    UkeFastRpcFiles *server = uke_fastrpc_files_init(&ops);
    assert(server);
    static const char seeded[] = "/persist/sensors/registry/registry/gyro_cal";
    uint8_t calibration[] = {1, 2, 3, 4};
    assert(!uke_fastrpc_files_seed(server, "/mnt/vendor/persist/sensors/registry/registry/gyro_cal",
                                  calibration, sizeof(calibration)));
    assert(uke_fastrpc_files_seed(server, seeded, calibration, sizeof(calibration)) == EEXIST);
    assert(uke_fastrpc_files_seed(server, "/vendor/etc/sensors/sns_reg_config",
                                 calibration, sizeof(calibration)) == EACCES);
    calibration[0] = 23;
    assert(!uke_fastrpc_listener_start(server, 0, 123, false));
    assert(!uke_fastrpc_listener_start(server, 2, 125, false));

    uint8_t words[32] = {0};
    const char path[] = "/odm/etc/sensors/config/sm7675_lsm6dso_0.json";
    uint32_t id = open_file(server, 2, path, "rb", 0);
    assert(id == 1);
    word(words, id);
    word(words + 4, 32);
    prepare(1, S(4, 1, 2));
    field(words, 8);
    output_size(8);
    output_size(32);
    roundtrip(server, 2, 0);
    assert(read32(returned + 8) == sizeof(asset_contents) - 1 && read32(returned + 12) == 1);
    assert(!memcmp(returned + 24, asset_contents, sizeof(asset_contents) - 1));
    assert(!open_file(server, 2, path, "wb", EACCES));
    assert(!open_file(server, 2, "/odm/etc/sensors/config/../../passwd", "rb", EINVAL));

    id = open_file(server, 2, seeded, "rb", 0);
    word(words, id);
    word(words + 4, 4);
    prepare(1, S(4, 1, 2));
    field(words, 8);
    output_size(8);
    output_size(4);
    roundtrip(server, 2, 0);
    assert(read32(returned + 8) == 4 && returned[24] == 1);

    const char temp[] = "/mnt/vendor/persist/sensors/registry/fstempfile";
    const char target[] = "/persist/sensors/registry/registry/sm7675_gyro";
    id = open_file(server, 0, temp, "w+b", 0);
    uint8_t payload[400];
    memset(payload, 0x37, sizeof(payload));
    word(words, id);
    word(words + 4, sizeof(payload));
    prepare(1, S(5, 2, 1));
    field(words, 8);
    field(payload, sizeof(payload));
    output_size(8);
    roundtrip(server, 0, 0);
    assert(fetches == 1 && read32(returned + 8) == sizeof(payload));

    word(words, 33);
    word(words + 4, sizeof(temp));
    word(words + 8, sizeof(target));
    prepare(1, S(31, 3, 0));
    field(words, 12);
    field(temp, sizeof(temp));
    field(target, sizeof(target));
    roundtrip(server, 0, 0);
    assert(!open_file(server, 2, temp, "rb", ENOENT));
    id = open_file(server, 2, target, "rb", 0);
    word(words, id);
    word(words + 4, sizeof(payload));
    prepare(1, S(4, 1, 2));
    field(words, 8);
    output_size(8);
    output_size(sizeof(payload));
    roundtrip(server, 2, 0);
    assert(read32(returned + 8) == sizeof(payload));
    assert(!memcmp(returned + 24, payload, sizeof(payload)));

    memset(words, 0, sizeof(words));
    word(words, UINT32_MAX);
    word(words + 4, 4);
    word(words + 8, 0x1000);
    word(words + 24, 4096);
    prepare(2, S(2, 1, 1));
    field(words, sizeof(words));
    output_size(16);
    roundtrip(server, 2, 0);
    assert(maps == 1 && read32(returned + 8) == 0xabcdef);
    memcpy(words, returned + 16, 8);
    word(words + 8, 4096);
    word(words + 12, 0);
    prepare(2, S(3, 1, 0));
    field(words, 16);
    roundtrip(server, 2, 0);
    assert(unmaps == 1);

    prepare(1, S(0, 3, 1));
    field(words, 8);
    word(incoming, UINT32_MAX);
    roundtrip(server, 2, 14);

    assert(!uke_fastrpc_listener_release(server, 0, 123));
    assert(!uke_fastrpc_listener_release(server, 2, 125));
    named_sensor_attach = true;
    assert(!uke_fastrpc_listener_start(server, 2, 125, true));
    assert(!uke_fastrpc_listener_release(server, 2, 125));
    uke_fastrpc_files_destroy(server);
}
