/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#ifndef UKE_SSC_OEM_ASSETS_H
#define UKE_SSC_OEM_ASSETS_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    const uint8_t *base;
    uint32_t count;
} UkeSscOemAssets;

/* A view into the caller's immutable, retained payload object. */
bool uke_ssc_oem_init(UkeSscOemAssets *out, const void *base, size_t size);
bool uke_ssc_oem_find(const UkeSscOemAssets *assets, const char *path, const uint8_t **bytes, uint32_t *length);
bool uke_ssc_oem_at(const UkeSscOemAssets *assets, uint32_t index, const char **path,
                    const uint8_t **bytes, uint32_t *length);

#ifdef __cplusplus
}
#endif
#endif
