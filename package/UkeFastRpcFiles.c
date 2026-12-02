// SPDX-License-Identifier: BSD-2-Clause-Patent
// Wire ABI checked against Qualcomm FastRPC 89508eae
// (adsp_listener_stub.c, remotectl_stub.c, apps_{std,mem}_skel.c).
#include "UkeFastRpcFiles.h"
#include "UkeFastRpcCore.h"

#include <stdbool.h>
#include <string.h>

enum {
    kPath = 256, kFiles = 384, kHandles = 24, kRegistryBytes = 8 * 1024 * 1024,
    kInline = 256, kArgs = 8, kBuffer = UKE_FASTRPC_FILE_IO_MAX + 1024,
    kBadParam = 14, kUnsupported = 20, kNoMemory = 2, kBadSize = 77,
    kENOENT = 2, kEIO = 5, kEBADF = 9, kEACCES = 13, kEEXIST = 17,
    kENOTDIR = 20, kEISDIR = 21, kEINVAL = 22, kEMFILE = 24, kENOSPC = 28,
    kRemotectl = 0, kAppsStd = 1, kAppsMem = 2, kInit = 1, kListener = 3,
};

typedef struct {
    char path[kPath];
    uint8_t *bytes;
    size_t length, capacity;
    unsigned handles;
} RamFile;

typedef struct {
    const uint8_t *asset;
    RamFile *file;
    size_t size, pos;
    bool open, write, append, eof;
    char dir[kPath];
} FileHandle;

typedef struct {
    uint32_t ctx, status;
    uint8_t *request, *reply;
    size_t reply_size;
    FileHandle handles[kHandles];
    bool attached, active;
} Listener;

struct UkeFastRpcFiles {
    UkeFastRpcFileOps ops;
    Listener listeners[2];
    RamFile files[kFiles];
    size_t ram;
};

typedef struct {
    uint8_t *bytes;
    size_t used;
    const uint8_t *lengths;
    unsigned count, next;
} Reply;

static const char registry[] = "/persist/sensors/registry";
static const char regdir[] = "/persist/sensors/registry/registry";
static const char env_path[] = "/dsp/adsp;/vendor/dsp;/vendor/lib/rfsa/adsp";
static const char *const asset_dirs[] = {
    "/vendor/etc/sensors/config", "/odm/etc/sensors/config", "/sys/devices/soc0",
    "/dsp/adsp", "/vendor/etc/acdbdata",
};

static uint32_t le32(const void *buffer)
{
    const uint8_t *p = buffer;
    return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

static uint64_t le64(const void *buffer)
{
    const uint8_t *p = buffer;
    return le32(p) | (uint64_t)le32(p + 4) << 32;
}

static void put32(void *buffer, uint32_t value)
{
    uint8_t *p = buffer;
    for (unsigned i = 0; i < 4; ++i)
        p[i] = (uint8_t)(value >> (8 * i));
}

static void put64(void *buffer, uint64_t value)
{
    uint8_t *p = buffer;
    put32(p, (uint32_t)value);
    put32(p + 4, (uint32_t)(value >> 32));
}

static uint32_t scalars(unsigned method, unsigned in, unsigned out)
{
    return method << 24 | in << 16 | out << 8;
}

static Listener *listener_for(UkeFastRpcFiles *state, unsigned pd)
{
    if (!state)
        return NULL;
    if (pd == UKE_FASTRPC_ROOT_PD)
        return &state->listeners[0];
    return pd == UKE_FASTRPC_SENSORS_PD ? &state->listeners[1] : NULL;
}

static const char *terminator(const char *bytes, size_t length)
{
    for (size_t i = 0; i < length; ++i)
        if (!bytes[i]) return bytes + i;
    return NULL;
}

static const char *argument_string(UkeFastRpcIn arg, size_t expected)
{
    const char *str = arg.data;
    if (!str || expected != arg.length || !expected || expected > kPath ||
        str[expected - 1] || terminator(str, expected - 1))
        return NULL;
    return str;
}

static bool match_dir(const char *path, const char *dir)
{
    size_t length = strlen(dir);
    return !strncmp(path, dir, length) && (path[length] == '/' || !path[length]);
}

static bool component(const char *name, size_t len)
{
    return len && !(len == 1 && name[0] == '.') &&
           !(len == 2 && name[0] == '.' && name[1] == '.');
}

static bool canonical(const char *path, char *out)
{
    const char *alias = "";
    if (*path != '/')
        return false;
    if (match_dir(path, "/mnt/vendor/persist"))
        path += strlen("/mnt/vendor");
    else if (match_dir(path, "/system/vendor"))
        path += strlen("/system");
    else if (match_dir(path, "/usr/lib/qcom/adsp")) {
        path += strlen("/usr/lib/qcom/adsp");
        alias = "/dsp/adsp";
    } else if (match_dir(path, "/vendor/dsp") || match_dir(path, "/vendor/lib/rfsa/adsp")) {
        path += match_dir(path, "/vendor/dsp") ? strlen("/vendor/dsp") : strlen("/vendor/lib/rfsa/adsp");
        alias = "/dsp/adsp";
    }
    size_t used = strlen(alias);
    memcpy(out, alias, used);
    while (*path) {
        while (*path == '/')
            ++path;
        if (!*path)
            break;
        const char *start = path;
        while (*path && *path != '/') {
            if ((unsigned char)*path < 0x20 || (unsigned char)*path > 0x7e || *path == '\\')
                return false;
            ++path;
        }
        size_t len = (size_t)(path - start);
        if (!component(start, len) || len >= kPath - used - 1)
            return false;
        out[used++] = '/';
        memcpy(out + used, start, len);
        used += len;
    }
    if (!used)
        out[used++] = '/';
    out[used] = 0;
    return true;
}

static bool mutable_path(const char *path)
{
    if (match_dir(path, regdir) && path[sizeof(regdir) - 1] == '/')
        return !strchr(path + sizeof(regdir), '/');
    if (!match_dir(path, registry) || path[sizeof(registry) - 1] != '/')
        return false;
    const char *name = path + sizeof(registry);
    return !strcmp(name, "fstempfile") || !strcmp(name, "sns_reg_version") ||
        !strcmp(name, "file1") || !strcmp(name, "file2");
}

static bool known_dir(const char *path)
{
    if (!strcmp(path, registry) || !strcmp(path, regdir))
        return true;
    for (unsigned i = 0; i < sizeof(asset_dirs) / sizeof(asset_dirs[0]); ++i)
        if (!strcmp(path, asset_dirs[i]))
            return true;
    return false;
}

static bool asset_path(const char *path)
{
    if (!strcmp(path, "/vendor/etc/sensors/sns_reg_config"))
        return true;
    for (unsigned i = 0; i < sizeof(asset_dirs) / sizeof(asset_dirs[0]); ++i)
        if (match_dir(path, asset_dirs[i]) && strcmp(path, asset_dirs[i]))
            return true;
    return false;
}

static RamFile *find_ram(UkeFastRpcFiles *state, const char *path)
{
    for (unsigned i = 0; i < kFiles; ++i)
        if (state->files[i].path[0] && !strcmp(path, state->files[i].path))
            return &state->files[i];
    return NULL;
}

static RamFile *create_ram(UkeFastRpcFiles *state, const char *path)
{
    for (unsigned i = 0; i < kFiles; ++i) {
        RamFile *file = &state->files[i];
        if (!file->path[0] && !file->handles) {
            memcpy(file->path, path, strlen(path) + 1);
            return file;
        }
    }
    return NULL;
}

static void recycle_ram(UkeFastRpcFiles *state, RamFile *file)
{
    if (!file || file->handles || file->path[0])
        return;
    if (file->bytes) {
        state->ops.deallocate(state->ops.context, file->bytes, file->capacity);
        state->ram -= file->capacity;
    }
    memset(file, 0, sizeof(*file));
}

static bool resize(UkeFastRpcFiles *state, RamFile *file, size_t length)
{
    if (length > UKE_FASTRPC_FILE_IO_MAX)
        return false;
    if (length > file->capacity) {
        size_t capacity = (length + 4095) & ~(size_t)4095;
        if (capacity - file->capacity > kRegistryBytes - state->ram)
            return false;
        uint8_t *data = state->ops.allocate(state->ops.context, capacity);
        if (!data)
            return false;
        if (file->length)
            memcpy(data, file->bytes, file->length);
        if (file->bytes)
            state->ops.deallocate(state->ops.context, file->bytes, file->capacity);
        state->ram += capacity - file->capacity;
        file->bytes = data;
        file->capacity = capacity;
    }
    if (length > file->length)
        memset(file->bytes + file->length, 0, length - file->length);
    file->length = length;
    return true;
}

static bool file_mode(const char *str, bool *write, bool *create, bool *append, bool *truncate)
{
    if (*str != 'r' && *str != 'w' && *str != 'a')
        return false;
    *create = *str != 'r';
    *append = *str == 'a';
    *truncate = *str == 'w';
    *write = *create;
    bool binary = false, plus = false;
    for (++str; *str; ++str) {
        if (*str == '+' && !plus) {
            *write = plus = true;
        } else if (*str == 'b' && !binary) {
            binary = true;
        } else {
            return false;
        }
    }
    return true;
}

static FileHandle *handle_at(Listener *listener, uint64_t id, bool directory)
{
    if (!id || id > kHandles)
        return NULL;
    FileHandle *handle = &listener->handles[id - 1];
    return handle->open && (handle->dir[0] != 0) == directory ? handle : NULL;
}

static int free_handle(Listener *listener)
{
    for (unsigned i = 0; i < kHandles; ++i)
        if (!listener->handles[i].open)
            return (int)i;
    return -1;
}

static void close_handle(UkeFastRpcFiles *state, FileHandle *handle)
{
    RamFile *file = handle->file;
    if (file)
        --file->handles;
    memset(handle, 0, sizeof(*handle));
    recycle_ram(state, file);
}

static int open_file(UkeFastRpcFiles *state, Listener *listener, const char *raw,
                     const char *mode, uint32_t *handle)
{
    char path[kPath];
    bool write, create, append, truncate;
    if (!canonical(raw, path) || !file_mode(mode, &write, &create, &append, &truncate))
        return kEINVAL;
    if (known_dir(path))
        return kEISDIR;
    const int index = free_handle(listener);
    if (index < 0)
        return kEMFILE;
    FileHandle *slot = &listener->handles[index];
    if (mutable_path(path)) {
        RamFile *file = find_ram(state, path);
        if (!file && create)
            file = create_ram(state, path);
        if (!file)
            return create ? kENOSPC : kENOENT;
        ++file->handles;
        slot->file = file;
        if (truncate)
            file->length = 0;
        slot->pos = append ? file->length : 0;
        slot->append = append;
        slot->write = write;
    } else {
        if (write)
            return kEACCES;
        if (!asset_path(path))
            return kENOENT;
        int rc = state->ops.get_file(state->ops.context, path, &slot->asset, &slot->size);
        if (rc)
            return rc;
    }
    slot->open = true;
    *handle = (uint32_t)index + 1;
    return 0;
}

static int lookup_stat(UkeFastRpcFiles *state, const char *raw, bool *directory, size_t *length)
{
    char path[kPath];
    if (!canonical(raw, path))
        return kEINVAL;
    *directory = known_dir(path);
    if (*directory) {
        *length = 0;
        return 0;
    }
    RamFile *file = find_ram(state, path);
    if (file) {
        *length = file->length;
        return 0;
    }
    const uint8_t *bytes;
    return asset_path(path) ? state->ops.get_file(state->ops.context, path, &bytes, length) : kENOENT;
}

static uint8_t *append(Reply *reply, size_t length)
{
    if (reply->next >= reply->count || length > kBuffer || kBuffer - reply->used < 8)
        return NULL;
    if (reply->lengths && le32(reply->lengths + 4 * reply->next) != length)
        return NULL;
    ++reply->next;
    size_t offset = reply->used + 4;
    if (length)
        offset = (offset + 7) & ~(size_t)7;
    if (length > kBuffer - offset)
        return NULL;
    put32(reply->bytes + reply->used, (uint32_t)length);
    memset(reply->bytes + reply->used + 4, 0, offset - reply->used - 4 + length);
    reply->used = offset + length;
    return reply->bytes + offset;
}

static bool decode(const uint8_t *buffer, size_t length, UkeFastRpcIn *args, unsigned count,
                   Reply *reply)
{
    size_t offset = 0;
    for (unsigned i = 0; i < count; ++i) {
        if (offset > length || length - offset < 4)
            return false;
        size_t size = le32(buffer + offset);
        offset += 4;
        if (size)
            offset = (offset + 7) & ~(size_t)7;
        if (offset > length || size > length - offset)
            return false;
        args[i] = (UkeFastRpcIn){buffer + offset, size};
        offset += size;
    }
    // Linux's older listener takes lengths from the QAIC signature. The
    // current Qualcomm listener also receives the output lengths on the wire.
    if (offset != length) {
        if (length - offset != reply->count * 4)
            return false;
        reply->lengths = buffer + offset;
    }
    return true;
}

static int remote_control(unsigned method, const UkeFastRpcIn *in, unsigned ni, unsigned no, Reply *reply)
{
    if (method == 0 && ni == 2 && no == 2 && in[0].length == 8) {
        const char *name = argument_string(in[1], le32(in[0].data));
        const size_t errlen = le32((const uint8_t *)in[0].data + 4);
        if (!name || errlen > kPath)
            return kBadParam;
        uint32_t handle;
        if (!strcmp(name, "apps_std"))
            handle = kAppsStd;
        else if (!strcmp(name, "apps_mem"))
            handle = kAppsMem;
        else if (!strcmp(name, "remotectl"))
            handle = kRemotectl;
        else
            return -5;
        uint8_t *out = append(reply, 8);
        if (!out || !append(reply, errlen))
            return kNoMemory;
        put32(out, handle);
        return 0;
    }
    if (method == 1 && ni == 1 && no == 2 && in[0].length == 8) {
        const size_t errlen = le32((const uint8_t *)in[0].data + 4);
        if (le32(in[0].data) > kAppsMem || errlen > kPath)
            return kBadParam;
        return append(reply, 4) && append(reply, errlen) ? 0 : kNoMemory;
    }
    return kUnsupported;
}

static int memory_request(UkeFastRpcFiles *state, unsigned pd, unsigned method,
                          const UkeFastRpcIn *in, unsigned ni, unsigned no, Reply *reply)
{
    if (ni != 1 || method > 3)
        return kUnsupported;
    const bool wide = method >= 2, mapping = !(method & 1);
    if (no != (unsigned)mapping || in[0].length != (mapping ? (wide ? 32u : 20u) : (wide ? 16u : 8u)))
        return kBadParam;
    const uint8_t *args = in[0].data;
    if (!mapping) {
        uint64_t va = wide ? le64(args) : le32(args);
        uint64_t length = wide ? le64(args + 8) : le32(args + 4);
        if (!state->ops.unmap || !length || length > SIZE_MAX)
            return kUnsupported;
        return state->ops.unmap(state->ops.context, pd, va, (size_t)length);
    }
    const uint64_t hint = wide ? le64(args + 16) : le32(args + 12);
    const uint64_t length = wide ? le64(args + 24) : le32(args + 16);
    if (!state->ops.map || !length || length > SIZE_MAX)
        return kUnsupported;
    uint64_t token = 0, va = 0;
    int result = state->ops.map(state->ops.context, pd, (int32_t)le32(args),
                                le32(args + 4), le32(args + 8), hint, (size_t)length, &token, &va);
    if (result)
        return result;
    if (!va || (!wide && (token > UINT32_MAX || va > UINT32_MAX))) {
        state->ops.unmap(state->ops.context, pd, va, (size_t)length);
        return kBadSize;
    }
    uint8_t *out = append(reply, wide ? 16 : 8);
    if (!out) {
        state->ops.unmap(state->ops.context, pd, va, (size_t)length);
        return kNoMemory;
    }
    if (wide) {
        put64(out, token);
        put64(out + 8, va);
    } else {
        put32(out, (uint32_t)token);
        put32(out + 4, (uint32_t)va);
    }
    return 0;
}

static int open_request(UkeFastRpcFiles *state, Listener *listener, unsigned method,
                        const UkeFastRpcIn *in, unsigned ni, unsigned no, Reply *reply)
{
    const unsigned strings = method == 19 ? 4 : 2;
    if (ni != strings + 1 || no != 1 || in[0].length != (strings + (method == 1)) * 4)
        return kBadParam;
    const uint8_t *lengths = in[0].data;
    FileHandle *old = NULL;
    if (method == 1) {
        old = handle_at(listener, le32(lengths), false);
        if (!old)
            return kEBADF;
        lengths += 4;
    }
    const char *names[4] = {0};
    for (unsigned i = 0; i < strings; ++i) {
        names[i] = argument_string(in[i + 1], le32(lengths + 4 * i));
        if (!names[i])
            return kBadParam;
    }
    const char *path = names[strings - 2], *mode = names[strings - 1];
    char absolute[kPath];
    if (method == 19 && path[0] != '/') {
        if ((strcmp(names[0], "ADSP_LIBRARY_PATH") && strcmp(names[0], "DSP_LIBRARY_PATH")) ||
            strcmp(names[1], ";") || strlen(path) + sizeof("/dsp/adsp/") > kPath)
            return kENOENT;
        memcpy(absolute, "/dsp/adsp/", sizeof("/dsp/adsp/") - 1);
        memcpy(absolute + sizeof("/dsp/adsp/") - 1, path, strlen(path) + 1);
        path = absolute;
    }
    uint8_t *out = append(reply, 4);
    if (!out)
        return kNoMemory;
    uint32_t id;
    int rc = open_file(state, listener, path, mode, &id);
    if (rc)
        return rc;
    if (old)
        close_handle(state, old);
    put32(out, id);
    return 0;
}

static int list_child(UkeFastRpcFiles *state, const char *dir, unsigned index, char *name)
{
    if (!strcmp(dir, registry) || !strcmp(dir, regdir)) {
        if (!strcmp(dir, registry) && !index--) {
            memcpy(name, "registry", sizeof("registry"));
            return 0;
        }
        size_t prefix = strlen(dir);
        for (unsigned i = 0; i < kFiles; ++i) {
            const char *path = state->files[i].path;
            if (match_dir(path, dir) && path[prefix] == '/') {
                const char *child = path + prefix + 1;
                if (!strchr(child, '/') && !index--) {
                    memcpy(name, child, strlen(child) + 1);
                    return 0;
                }
            }
        }
        return kENOENT;
    }
    if (!state->ops.list_dir)
        return kENOENT;
    int rc = state->ops.list_dir(state->ops.context, dir, index, name, kPath);
    if (!rc) {
        const char *end = terminator(name, kPath);
        if (!end || !component(name, (size_t)(end - name)) || strchr(name, '/'))
            return kEIO;
    }
    return rc;
}

static int file_io(UkeFastRpcFiles *state, Listener *listener, unsigned method,
                   const UkeFastRpcIn *in, unsigned ni, unsigned no, Reply *reply)
{
    if (ni != (method == 5 ? 2u : 1u) || in[0].length != 8 || no != (method == 5 ? 1u : 2u))
        return kBadParam;
    const uint8_t *args = in[0].data;
    const size_t count = le32(args + 4);
    FileHandle *file = handle_at(listener, le32(args), false);
    if (!file)
        return kEBADF;
    if (count > UKE_FASTRPC_FILE_IO_MAX || (method == 5 && count != in[1].length))
        return kBadSize;
    uint8_t *out = append(reply, method == 20 ? 4 : 8);
    if (!out)
        return kNoMemory;
    if (method == 5) {
        if (!file->write || !file->file)
            return kEACCES;
        if (file->append)
            file->pos = file->file->length;
        if (count && (file->pos > UKE_FASTRPC_FILE_IO_MAX - count ||
            (file->pos + count > file->file->length && !resize(state, file->file, file->pos + count))))
            return kENOSPC;
        if (count)
            memcpy(file->file->bytes + file->pos, in[1].data, count);
        file->pos += count;
        put32(out, (uint32_t)count);
        return 0;
    }
    uint8_t *data = append(reply, count);
    if (!data)
        return kNoMemory;
    const uint8_t *source = file->file ? file->file->bytes : file->asset;
    const size_t length = file->file ? file->file->length : file->size;
    size_t actual = file->pos < length ? length - file->pos : 0;
    if (method == 20) {
        const size_t capacity = count ? count - 1 : 0;
        if (actual > capacity)
            actual = capacity;
        size_t line = 0;
        while (line < actual && source[file->pos + line++] != '\n') { }
        actual = line;
        file->eof = !actual && file->pos >= length;
        put32(out, file->eof);
    } else {
        if (actual > count)
            actual = count;
        file->eof = actual < count;
        put32(out, (uint32_t)actual);
        put32(out + 4, file->eof);
    }
    if (actual)
        memcpy(data, source + file->pos, actual);
    file->pos += actual;
    return 0;
}

static int file_control(UkeFastRpcFiles *state, Listener *listener, unsigned method,
                        const UkeFastRpcIn *in, unsigned ni, unsigned no, Reply *reply)
{
    const size_t input_bytes = method == 9 ? 12 : method == 32 ? 12 : 4;
    const unsigned outputs = method == 8 || method == 10 || method == 12 || method == 13;
    if (ni != 1 || no != outputs || in[0].length != input_bytes)
        return kBadParam;
    const uint8_t *args = (const uint8_t *)in[0].data + (method == 32 ? 4 : 0);
    FileHandle *handle = handle_at(listener, le32(args), false);
    if (!handle)
        return kEBADF;
    const size_t length = handle->file ? handle->file->length : handle->size;
    switch (method) {
    case 2: case 14: case 23:
        return 0;
    case 3:
        close_handle(state, handle);
        return 0;
    case 9: {
        const uint32_t where = le32(args + 8);
        if (where > 2)
            return kEINVAL;
        const size_t base = where == 1 ? handle->pos : where == 2 ? length : 0;
        if (base > INT32_MAX)
            return kEINVAL;
        const int64_t newpos = (int64_t)base + (int32_t)le32(args + 4);
        if (newpos < 0 || newpos > INT32_MAX)
            return kEINVAL;
        handle->pos = (size_t)newpos;
        handle->eof = false;
        return 0;
    }
    case 11:
        handle->pos = 0;
        handle->eof = false;
        return 0;
    case 32:
        if (!handle->write || !handle->file)
            return kEACCES;
        return resize(state, handle->file, le32(args + 4)) ? 0 : kENOSPC;
    case 8: case 10: case 12: case 13: {
        uint8_t *out = append(reply, method == 10 ? 8 : 4);
        if (!out)
            return kNoMemory;
        if (method == 10)
            put64(out, length);
        else
            put32(out, method == 8 ? (uint32_t)handle->pos : method == 12 ? handle->eof : 0);
        return 0;
    }
    default:
        return kUnsupported;
    }
}

static int rename_file(UkeFastRpcFiles *state, const char *old, const char *newname)
{
    char from[kPath], to[kPath];
    if (!canonical(old, from) || !canonical(newname, to))
        return kEINVAL;
    if (!mutable_path(from) || !mutable_path(to))
        return kEACCES;
    RamFile *file = find_ram(state, from);
    if (!file)
        return kENOENT;
    RamFile *target = find_ram(state, to);
    if (target == file)
        return 0;
    if (target) {
        target->path[0] = 0;
        recycle_ram(state, target);
    }
    memcpy(file->path, to, strlen(to) + 1);
    return 0;
}

static int path_request(UkeFastRpcFiles *state, Listener *listener, unsigned method,
                        const UkeFastRpcIn *in, unsigned ni, unsigned no, Reply *reply)
{
    const unsigned outputs = method == 22 || method == 26 || method == 31;
    const size_t in_words = method == 29 || method == 31 || method == 33 ? 2 : 1;
    if (ni != (method == 33 ? 3u : 2u) || no != outputs || in[0].length != in_words * 4 + (method == 33 ? 4 : 0))
        return kBadParam;
    const uint8_t *words = (const uint8_t *)in[0].data + (method >= 31 ? 4 : 0);
    const char *raw = argument_string(in[1], le32(words));
    if (!raw)
        return kBadParam;
    if (method == 33) {
        const char *target = argument_string(in[2], le32(words + 4));
        return target ? rename_file(state, raw, target) : kBadParam;
    }
    char path[kPath];
    if (!canonical(raw, path))
        return kEINVAL;
    switch (method) {
    case 24: {
        if (!mutable_path(path))
            return kEACCES;
        RamFile *file = find_ram(state, path);
        if (!file)
            return kENOENT;
        file->path[0] = 0;
        recycle_ram(state, file);
        return 0;
    }
    case 26: {
        if (!known_dir(path))
            return kENOENT;
        const int index = free_handle(listener);
        if (index < 0)
            return kEMFILE;
        uint8_t *out = append(reply, 8);
        if (!out)
            return kNoMemory;
        FileHandle *handle = &listener->handles[index];
        memcpy(handle->dir, path, strlen(path) + 1);
        handle->open = true;
        put64(out, (uint64_t)index + 1);
        return 0;
    }
    case 29:
        return !strcmp(path, registry) || !strcmp(path, regdir) ? kEEXIST : kEACCES;
    case 30:
        return kEACCES;
    case 22: case 31: {
        bool directory;
        size_t length = 0;
        int rc = lookup_stat(state, path, &directory, &length);
        if (method == 22) {
            if (rc && rc != kENOENT)
                return rc;
            uint8_t *out = append(reply, 1);
            if (!out)
                return kNoMemory;
            *out = !rc;
            return 0;
        }
        if (rc)
            return rc;
        uint8_t *out = append(reply, 96);
        if (!out)
            return kNoMemory;
        put64(out, 96);
        put64(out + 16, 1);
        put32(out + 24, directory ? 0040755 : 0100644);
        put32(out + 28, 1);
        put64(out + 40, length);
        return 0;
    }
    default:
        return kUnsupported;
    }
}

static int directory_request(UkeFastRpcFiles *state, Listener *listener, unsigned method,
                             const UkeFastRpcIn *in, unsigned ni, unsigned no, Reply *reply)
{
    if (ni != 1 || in[0].length != 8 || no != (method == 28))
        return kBadParam;
    FileHandle *dir = handle_at(listener, le64(in[0].data), true);
    if (!dir)
        return kEBADF;
    if (method == 27) {
        close_handle(state, dir);
        return 0;
    }
    uint8_t *out = append(reply, 264);
    if (!out)
        return kNoMemory;
    char name[kPath] = {0};
    const int rc = list_child(state, dir->dir, (unsigned)dir->pos, name);
    if (rc == kENOENT) {
        put32(out + 260, 1);
        return 0;
    }
    if (rc)
        return rc;
    size_t length = strlen(name);
    if (length >= 255)
        return kBadSize;
    put32(out, (uint32_t)++dir->pos);
    memcpy(out + 4, name, length);
    return 0;
}

static int environment_request(unsigned method, const UkeFastRpcIn *in, unsigned ni,
                               unsigned no, Reply *reply)
{
    const bool get = method == 16;
    if (ni != 2 || no != (get ? 2u : 0u) || in[0].length != (get ? 8u : 4u))
        return kBadParam;
    const char *name = argument_string(in[1], le32(in[0].data));
    if (!name)
        return kBadParam;
    if (method == 15)
        return 0;
    if (strcmp(name, "ADSP_LIBRARY_PATH") && strcmp(name, "DSP_LIBRARY_PATH"))
        return kENOENT;
    const size_t capacity = le32((const uint8_t *)in[0].data + 4);
    if (capacity < sizeof(env_path) || capacity > UKE_FASTRPC_FILE_IO_MAX)
        return kBadSize;
    uint8_t *size = append(reply, 4), *data = append(reply, capacity);
    if (!size || !data)
        return kNoMemory;
    put32(size, sizeof(env_path));
    memcpy(data, env_path, sizeof(env_path));
    return 0;
}

static int standard_request(UkeFastRpcFiles *state, Listener *listener, unsigned method,
                            const UkeFastRpcIn *in, unsigned ni, unsigned no, Reply *reply)
{
    switch (method) {
    case 0: case 1: case 19:
        return open_request(state, listener, method, in, ni, no, reply);
    case 4: case 5: case 20:
        return file_io(state, listener, method, in, ni, no, reply);
    case 2: case 3: case 8: case 9: case 10: case 11: case 12: case 13: case 14: case 23: case 32:
        return file_control(state, listener, method, in, ni, no, reply);
    case 22: case 24: case 26: case 29: case 30: case 31: case 33:
        return path_request(state, listener, method, in, ni, no, reply);
    case 27: case 28:
        return directory_request(state, listener, method, in, ni, no, reply);
    case 15: case 16:
        return environment_request(method, in, ni, no, reply);
    default:
        return kUnsupported;
    }
}

static int dispatch(UkeFastRpcFiles *state, Listener *listener, unsigned pd,
                    uint32_t handle, uint32_t sc, size_t length, Reply *reply)
{
    unsigned ni = (sc >> 16) & 0xff, no = (sc >> 8) & 0xff, method = (sc >> 24) & 0x1f;
    UkeFastRpcIn args[kArgs];
    reply->count = no;
    if (sc & UINT32_C(0xe00000ff) || ni > kArgs || no > kArgs ||
        !decode(listener->request, length, args, ni, reply))
        return kBadParam;
    if (method == 31) {
        if (!ni || args[0].length < 4)
            return kBadParam;
        method = le32(args[0].data);
        if (method < 31)
            return kBadParam;
    }
    if (handle == kRemotectl)
        return remote_control(method, args, ni, no, reply);
    if (handle == kAppsMem)
        return memory_request(state, pd, method, args, ni, no, reply);
    if (handle != kAppsStd)
        return kUnsupported;
    state->ops.lock(state->ops.context);
    const int rc = standard_request(state, listener, method, args, ni, no, reply);
    state->ops.unlock(state->ops.context);
    return rc;
}

UkeFastRpcFiles *uke_fastrpc_files_init(const UkeFastRpcFileOps *ops)
{
    if (!ops || !ops->invoke || !ops->get_file || !ops->allocate || !ops->deallocate ||
        !ops->lock || !ops->unlock || (ops->map && !ops->unmap))
        return NULL;
    UkeFastRpcFiles *state = ops->allocate(ops->context, sizeof(*state));
    if (!state)
        return NULL;
    memset(state, 0, sizeof(*state));
    state->ops = *ops;
    for (unsigned i = 0; i < 2; ++i) {
        Listener *listener = &state->listeners[i];
        listener->request = ops->allocate(ops->context, kBuffer);
        listener->reply = ops->allocate(ops->context, kBuffer);
        if (!listener->request || !listener->reply) {
            uke_fastrpc_files_destroy(state);
            return NULL;
        }
    }
    return state;
}

int uke_fastrpc_files_seed(UkeFastRpcFiles *state, const char *path, const uint8_t *data, size_t len)
{
    char dest[kPath];
    if (!state || !path || (!data && len) || !canonical(path, dest))
        return kEINVAL;
    if (!mutable_path(dest))
        return kEACCES;
    if (len > UKE_FASTRPC_FILE_IO_MAX)
        return kENOSPC;
    state->ops.lock(state->ops.context);
    int rc = kEEXIST;
    if (!find_ram(state, dest)) {
        RamFile *file = create_ram(state, dest);
        rc = kENOSPC;
        if (file) {
            if (resize(state, file, len)) {
                if (len)
                    memcpy(file->bytes, data, len);
                rc = 0;
            } else {
                file->path[0] = 0;
                recycle_ram(state, file);
            }
        }
    }
    state->ops.unlock(state->ops.context);
    return rc;
}

void uke_fastrpc_files_destroy(UkeFastRpcFiles *state)
{
    if (!state)
        return;
    const UkeFastRpcFileOps *ops = &state->ops;
    for (unsigned i = 0; i < 2; ++i) {
        if (state->listeners[i].request)
            ops->deallocate(ops->context, state->listeners[i].request, kBuffer);
        if (state->listeners[i].reply)
            ops->deallocate(ops->context, state->listeners[i].reply, kBuffer);
    }
    for (unsigned i = 0; i < kFiles; ++i)
        if (state->files[i].bytes)
            ops->deallocate(ops->context, state->files[i].bytes, state->files[i].capacity);
    ops->deallocate(ops->context, state, sizeof(*state));
}

static int attach(UkeFastRpcFiles *state, unsigned pd, uint32_t pid, bool release)
{
    uint8_t prim[4];
    put32(prim, pid);
    const UkeFastRpcIn in = {prim, sizeof(prim)};
    return state->ops.invoke(state->ops.context, pd, kInit, scalars(release ? 1 : 0, 1, 0), &in, NULL);
}

static int register_listener(UkeFastRpcFiles *state, unsigned pd)
{
    static const char module[] = "adsp_default_listener";
    uint8_t prim[8], result[8] = {0};
    char error[256];
    put32(prim, sizeof(module));
    put32(prim + 4, sizeof(error));
    const UkeFastRpcIn in[] = {{prim, sizeof(prim)}, {module, sizeof(module)}};
    UkeFastRpcOut out[] = {{result, sizeof(result)}, {error, sizeof(error)}};
    const UkeFastRpcFileOps *ops = &state->ops;
    int rc = ops->invoke(ops->context, pd, kRemotectl, scalars(0, 2, 2), in, out);
    if (rc)
        return rc;
    const uint32_t handle = le32(result);
    const int dl_error = (int32_t)le32(result + 4);
    if (dl_error || !handle || handle == UINT32_MAX)
        return dl_error ? dl_error : kBadParam;
    rc = ops->invoke(ops->context, pd, handle, scalars(0, 0, 0), NULL, NULL);
    put32(prim, handle);
    put32(prim + 4, 0);
    put32(result, 0);
    const int close_rc = ops->invoke(ops->context, pd, kRemotectl, scalars(1, 1, 2),
        in, (UkeFastRpcOut[]){{result, 4}, {NULL, 0}});
    return rc ? rc : close_rc ? close_rc : (int32_t)le32(result);
}

int uke_fastrpc_listener_start(UkeFastRpcFiles *state, unsigned pd, uint32_t pid, bool named_sensor_attach)
{
    Listener *listener = listener_for(state, pd);
    if (!listener || !pid || listener->attached)
        return kEINVAL;
    int rc;
    if (pd == UKE_FASTRPC_SENSORS_PD && named_sensor_attach) {
        // Qualcomm FastRPC process-group method 12, advertised by DSP capability 134.
        static const char name[] = "adsprpcd";
        uint8_t prim[8];
        put32(prim, pid);
        put32(prim + 4, sizeof(name));
        const UkeFastRpcIn in[] = {{prim, sizeof(prim)}, {name, sizeof(name)}};
        rc = state->ops.invoke(state->ops.context, pd, kInit, scalars(12, 2, 0), in, NULL);
    } else {
        rc = attach(state, pd, pid, false);
    }
    if (rc)
        return rc;
    listener->attached = true;
    rc = register_listener(state, pd);
    if (!rc)
        rc = state->ops.invoke(state->ops.context, pd, kListener, scalars(3, 0, 0), NULL, NULL);
    if (rc) {
        uke_fastrpc_listener_release(state, pd, pid);
        return rc;
    }
    listener->ctx = 0;
    listener->status = UINT32_MAX;
    listener->reply_size = 0;
    listener->active = true;
    return 0;
}

int uke_fastrpc_listener_next(UkeFastRpcFiles *state, unsigned pd)
{
    Listener *listener = listener_for(state, pd);
    if (!listener || !listener->active)
        return kEINVAL;
    uint8_t prim[16], result[16] = {0};
    put32(prim, listener->ctx);
    put32(prim + 4, listener->status);
    put32(prim + 8, (uint32_t)listener->reply_size);
    put32(prim + 12, kInline);
    const UkeFastRpcIn in[] = {{prim, sizeof(prim)}, {listener->reply, listener->reply_size}};
    UkeFastRpcOut out[] = {{result, sizeof(result)}, {listener->request, kInline}};
    const UkeFastRpcFileOps *ops = &state->ops;
    int rc = ops->invoke(ops->context, pd, kListener, scalars(4, 2, 2), in, out);
    if (rc)
        return rc;
    listener->ctx = le32(result);
    const uint32_t handle = le32(result + 4), sc = le32(result + 8);
    const size_t length = le32(result + 12);
    listener->reply_size = 0;
    if (length > kBuffer) {
        listener->status = kBadSize;
        return 0;
    }
    if (length > kInline) {
        const size_t remaining = length - kInline;
        put32(prim, listener->ctx);
        put32(prim + 4, kInline);
        put32(prim + 8, (uint32_t)remaining);
        put32(result, 0);
        rc = ops->invoke(ops->context, pd, kListener, scalars(5, 1, 2),
            (UkeFastRpcIn[]){{prim, 12}},
            (UkeFastRpcOut[]){{result, 4}, {listener->request + kInline, remaining}});
        if (rc < 0)
            return rc;
        // Firmware interfaces report either full length or bytes from offset.
        if (rc || (le32(result) != remaining && le32(result) != length)) {
            listener->status = rc ? (uint32_t)rc : kBadSize;
            return 0;
        }
    }
    Reply reply = {.bytes = listener->reply};
    rc = dispatch(state, listener, pd, handle, sc, length, &reply);
    listener->status = (uint32_t)rc;
    listener->reply_size = rc ? 0 : reply.used;
    return 0;
}

int uke_fastrpc_listener_release(UkeFastRpcFiles *state, unsigned pd, uint32_t pid)
{
    Listener *listener = listener_for(state, pd);
    if (!listener || !listener->attached || !pid)
        return kEINVAL;
    listener->active = false;
    listener->attached = false;
    state->ops.lock(state->ops.context);
    for (unsigned i = 0; i < kHandles; ++i)
        close_handle(state, &listener->handles[i]);
    state->ops.unlock(state->ops.context);
    return attach(state, pd, pid, true);
}
