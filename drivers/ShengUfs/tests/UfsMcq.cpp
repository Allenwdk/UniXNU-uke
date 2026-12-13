// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host unit tests for UFSHCI 4.0 MCQ register and queue math (UfsMcq.h).
#include <cassert>
#include <cstdint>
#include <cstdio>
#include "../UfsMcq.h"

int main ()
{
  static_assert (sizeof (UfsMcqCqe) == 32, "CQE must be 32 bytes");
  // SM7675 hardware MCQCAP = 0x20e0071f -> 32 queues, QCFGPTR = 0xe0 -> 0x1c000
  constexpr uint32_t sm7675McqCap = 0x20e0071fU;
  assert (ufsMcqMaxQueues (sm7675McqCap) == 32U);
  assert (ufsMcqCfgOffset (sm7675McqCap) == 0x1c000U);

  // Queue size in DWORDs: 33 entries * 8 DWORDs - 1 = 263 (0x107)
  assert (ufsMcqQueueSizeDwords (kMcqMaxEntries) == 263U);
  assert (ufsMcqCqAttrValue (kMcqMaxEntries) == 0x80000107U);
  assert (ufsMcqSqAttrValue (0U, kMcqMaxEntries) == 0x80000107U);
  assert (ufsMcqSqAttrValue (7U, kMcqMaxEntries) == 0x80070107U);

  // Operational region offsets relative to UFS_HC_BASE = 0x01d84000
  constexpr uint64_t hcBase = 0x01d84000ULL;
  assert (ufsMcqOprOffset (hcBase, 0U, kMcqOprSqdOff) == 0x21000U);
  assert (ufsMcqOprOffset (hcBase, 0U, kMcqOprCqdOff) == 0x21080U);
  assert (ufsMcqOprOffset (hcBase, 0U, kMcqOprCqisOff) == 0x210c0U);
  assert (ufsMcqOprOffset (hcBase, 7U, kMcqOprSqdOff) == 0x21700U);
  assert (ufsMcqOprOffset (hcBase, 7U, kMcqOprCqdOff) == 0x21780U);

  // Ring pointer wrap-around and byte conversion
  assert (ufsMcqNextSlot (0U, kMcqMaxEntries) == 1U);
  assert (ufsMcqNextSlot (31U, kMcqMaxEntries) == 32U);
  assert (ufsMcqNextSlot (32U, kMcqMaxEntries) == 0U);
  assert (ufsMcqSlotToBytes (0U) == 0U);
  assert (ufsMcqSlotToBytes (32U) == 1024U);
  assert (ufsMcqBytesToSlot (0U, kMcqMaxEntries) == 0U);
  assert (ufsMcqBytesToSlot (1024U, kMcqMaxEntries) == 32U);
  assert (ufsMcqBytesToSlot (1056U, kMcqMaxEntries) == 0U);

  // MAC encoding in REG_UFS_MCQ_CFG bits [16:8]
  assert (ufsMcqEncodeMac (0x00000001U, 64U) == ((63U << 8) | 1U));
  assert (ufsMcqEncodeMac (0xfff00005U, 32U) == (0xfff00005U | (31U << 8)));

  // CQE UCD base address masking (bits [63:7])
  assert ((0x81234585ULL & kMcqCqeUcdBaMask) == 0x81234580ULL);

  puts ("PASS: UfsMcq register layout, queue geometry, wrap-around, MAC encoding and CQE mask");
  return 0;
}
