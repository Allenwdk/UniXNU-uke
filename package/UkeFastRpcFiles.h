// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define UKE_FASTRPC_FILE_IO_MAX (256u * 1024u)

typedef struct { const void *data; size_t length; } UkeFastRpcIn;
typedef struct { void *data; size_t length; } UkeFastRpcOut;

typedef struct {
    void *context;
    // Positive DSP result or negative transport failure. Buffers may be large
    // and have no guarantee of lifetime after invoke() returns.
    int (*invoke)(void *, unsigned pd, uint32_t handle, uint32_t scalars,
                  const UkeFastRpcIn *, UkeFastRpcOut *);
    // Returned asset bytes remain immutable for the duration of a session.
    int (*get_file)(void *, const char *absolute_path, const uint8_t **, size_t *);
    // Enumerate direct children. Return 0 and a NUL-terminated component,
    // or ENOENT at end. The file service owns name's storage.
    int (*list_dir)(void *, const char *absolute_path, uint32_t index, char *name, size_t capacity);
    void *(*allocate)(void *, size_t);
    void (*deallocate)(void *, void *, size_t);
    void (*lock)(void *);
    void (*unlock)(void *);
    // Transport allocates, maps and owns each DSP-accessible buffer.
    int (*map)(void *, unsigned pd, int32_t heap, uint32_t flags, uint32_t dsp_flags,
               uint64_t dsp_hint, size_t size, uint64_t *ap_token, uint64_t *dsp_va);
    int (*unmap)(void *, unsigned pd, uint64_t dsp_va, size_t size);
} UkeFastRpcFileOps;

typedef struct UkeFastRpcFiles UkeFastRpcFiles;

UkeFastRpcFiles *uke_fastrpc_files_init(const UkeFastRpcFileOps *);
// Import a factory registry record by copy before starting either listener.
int uke_fastrpc_files_seed(UkeFastRpcFiles *, const char *path, const uint8_t *data, size_t len);
// Call only after both listener workers and their transport are quiescent.
void uke_fastrpc_files_destroy(UkeFastRpcFiles *);
// One synchronous worker per PD; terminate/restart the transport generation
// when next() fails. release() runs only after that PD's next() has returned.
int uke_fastrpc_listener_start(UkeFastRpcFiles *, unsigned pd, uint32_t pid, bool named_sensor_attach);
int uke_fastrpc_listener_next(UkeFastRpcFiles *, unsigned pd);
int uke_fastrpc_listener_release(UkeFastRpcFiles *, unsigned pd, uint32_t pid);

#ifdef __cplusplus
}
#endif
