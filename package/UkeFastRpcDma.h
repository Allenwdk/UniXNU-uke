/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#pragma once
#include <stdint.h>

enum : uint32_t {
    UkeFastRpcDmaBytes = 4 * 1024 * 1024,
    UkeFastRpcDmaIova = 0x20000000,
    UkeFastRpcDmaPage = 4096,
};

// Both domains must be ready before PAS starts. On a partial programming
// failure the affected banks and backing memory remain owned until reboot.
bool uke_fastrpc_dma_prepare();
uint8_t *uke_fastrpc_dma_base(unsigned domain);
uint64_t uke_fastrpc_dma_address(unsigned domain, uint32_t offset);
