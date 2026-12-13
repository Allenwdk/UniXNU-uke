// SPDX-License-Identifier: BSD-2-Clause-Patent
// UFSHCI 4.0 Multi-Circular Queue (MCQ) register layout and queue helpers for SM7675 (uke).
// Register offsets match UFSHCI 4.0 and Linux drivers/ufs/core/ufs-mcq.c.
#ifndef NATIVE_UFS_MCQ_H
#define NATIVE_UFS_MCQ_H

#include <stdint.h>

#ifndef UFS_MCQ_DEFAULT_ENABLE
#define UFS_MCQ_DEFAULT_ENABLE 1U
#endif

#ifndef UFS_MCQ_SQD_BASE
#define UFS_MCQ_SQD_BASE 0x01da5000ULL
#endif

#ifndef UFS_MCQ_SQD_SIZE
#define UFS_MCQ_SQD_SIZE 0x2000U
#endif

#ifndef UFS_MCQ_VS_BASE
#define UFS_MCQ_VS_BASE 0x01da4000ULL
#endif

#ifndef UFS_MCQ_VS_SIZE
#define UFS_MCQ_VS_SIZE 0x10U
#endif

// Standard HCI registers (relative to UFS_HC_BASE = 0x01d84000)
static constexpr uint32_t kMcqRegCap         = 0x00U;
static constexpr uint32_t kMcqRegMcqCap      = 0x04U;
static constexpr uint32_t kMcqRegVer         = 0x08U;
static constexpr uint32_t kMcqRegIs          = 0x20U;
static constexpr uint32_t kMcqRegIe          = 0x24U;
static constexpr uint32_t kMcqRegUtrlRsr     = 0x60U;
static constexpr uint32_t kMcqRegUtmrlRsr    = 0x80U;
static constexpr uint32_t kMcqRegMemCfg      = 0x300U;
static constexpr uint32_t kMcqRegMcqCfg      = 0x380U;

static constexpr uint32_t kMcqCapSupported   = 1U << 30;      // CAP.MCQS
static constexpr uint32_t kMcqModeSelect     = 1U << 0;       // REG_UFS_MEM_CFG bit 0
static constexpr uint32_t kMcqCfgMacShift    = 8U;            // REG_UFS_MCQ_CFG bits 16:8
static constexpr uint32_t kMcqCfgMacMask     = 0x1ffU << 8;
static constexpr uint32_t kMcqCqEventStatus  = 0x100000U;     // IS/IE bit 20 (CQES)

// SM7675 OEM MCQ MMIO windows
static constexpr uint64_t kMcqSqdPhys        = UFS_MCQ_SQD_BASE;
static constexpr uint32_t kMcqSqdSize        = UFS_MCQ_SQD_SIZE;
static constexpr uint64_t kMcqVsPhys         = UFS_MCQ_VS_BASE;
static constexpr uint32_t kMcqVsSize         = UFS_MCQ_VS_SIZE;
static constexpr uint32_t kMcqVsOcqsOffset   = 0x08U;         // 32-bit outstanding CQ bitmap
static constexpr uint32_t kMcqOprStride      = 0x100U;        // 256 B per queue
static constexpr uint32_t kMcqQcfgSize       = 0x40U;         // 64 B per queue in mcq_cfg

// Per-queue configuration register offsets (relative to mcq_cfg + q * kMcqQcfgSize)
static constexpr uint32_t kMcqRegSqAttr      = 0x00U;
static constexpr uint32_t kMcqRegSqLba       = 0x04U;
static constexpr uint32_t kMcqRegSqUba       = 0x08U;
static constexpr uint32_t kMcqRegSqDao       = 0x0cU;
static constexpr uint32_t kMcqRegSqIsao      = 0x10U;
static constexpr uint32_t kMcqRegCqAttr      = 0x20U;
static constexpr uint32_t kMcqRegCqLba       = 0x24U;
static constexpr uint32_t kMcqRegCqUba       = 0x28U;
static constexpr uint32_t kMcqRegCqDao       = 0x2cU;
static constexpr uint32_t kMcqRegCqIsao      = 0x30U;

// Per-queue runtime sub-region offsets within each 0x100-byte stride
static constexpr uint32_t kMcqOprSqdOff      = 0x00U;         // +0x00 SQHP, +0x04 SQTP
static constexpr uint32_t kMcqOprSqisOff     = 0x40U;
static constexpr uint32_t kMcqOprCqdOff      = 0x80U;         // +0x00 CQHP, +0x04 CQTP
static constexpr uint32_t kMcqOprCqisOff     = 0xc0U;         // +0x00 CQIS, +0x04 CQIE

static constexpr uint32_t kMcqRegHp          = 0x00U;
static constexpr uint32_t kMcqRegTp          = 0x04U;
static constexpr uint32_t kMcqRegCqis        = 0x00U;
static constexpr uint32_t kMcqRegCqie        = 0x04U;
static constexpr uint32_t kMcqCqisTeps       = 0x1U;

// Queue geometry: 8 hardware queues (1 per SM7675 core), 33 entries each (32 active + 1 sentinel)
static constexpr uint32_t kMcqQueues         = 8U;
static constexpr uint32_t kMcqMaxEntries     = 33U;
static constexpr uint32_t kMcqEntryBytes     = 32U;
static constexpr uint32_t kMcqEntryDwords    = 8U;
static constexpr uint64_t kMcqCqeUcdBaMask   = ~0x7fULL;      // bits [63:7] = UCD phys addr, [4:0] = SQ ID

struct UfsMcqCqe {
  uint64_t ucdBaseAddr;
  uint16_t rspLen;
  uint16_t rspOffset;
  uint16_t prdtLen;
  uint16_t prdtOffset;
  uint8_t  ocs;
  uint8_t  extErr;
  uint16_t reserved1;
  uint8_t  taskTag;
  uint8_t  lun;
  uint8_t  iid;
  uint8_t  reserved2;
  uint32_t reserved3[2];
};
static_assert (sizeof (UfsMcqCqe) == 32, "UFSHCI 4.0 CQE must be 32 bytes");

static inline uint32_t ufsMcqMaxQueues (uint32_t mcqCap)
{
  return (mcqCap & 0xffU) + 1U;
}

static inline uint32_t ufsMcqCfgOffset (uint32_t mcqCap)
{
  return ((mcqCap >> 16) & 0xffU) * 0x200U;
}

static inline uint32_t ufsMcqQueueSizeDwords (uint32_t maxEntries)
{
  return maxEntries * kMcqEntryDwords - 1U;
}

static inline uint32_t ufsMcqCqAttrValue (uint32_t maxEntries)
{
  return (1U << 31) | ufsMcqQueueSizeDwords (maxEntries);
}

static inline uint32_t ufsMcqSqAttrValue (uint32_t qid, uint32_t maxEntries)
{
  return (1U << 31) | ((qid & 0xffU) << 16) | ufsMcqQueueSizeDwords (maxEntries);
}

static inline uint32_t ufsMcqOprOffset (uint64_t hcBase, uint32_t qid, uint32_t subOff)
{
  const uint32_t baseOff = static_cast<uint32_t> (kMcqSqdPhys - hcBase);
  return baseOff + qid * kMcqOprStride + subOff;
}

static inline uint32_t ufsMcqNextSlot (uint32_t cur, uint32_t maxEntries)
{
  ++cur;
  return cur >= maxEntries ? 0U : cur;
}

static inline uint32_t ufsMcqSlotToBytes (uint32_t slot)
{
  return slot * kMcqEntryBytes;
}

static inline uint32_t ufsMcqBytesToSlot (uint32_t bytes, uint32_t maxEntries)
{
  const uint32_t s = bytes / kMcqEntryBytes;
  return s < maxEntries ? s : 0U;
}

static inline uint32_t ufsMcqEncodeMac (uint32_t oldCfg, uint32_t maxActiveCmds)
{
  const uint32_t enc = (maxActiveCmds > 0 ? maxActiveCmds - 1U : 0U) & 0x1ffU;
  return (oldCfg & ~kMcqCfgMacMask) | (enc << kMcqCfgMacShift);
}

#endif
