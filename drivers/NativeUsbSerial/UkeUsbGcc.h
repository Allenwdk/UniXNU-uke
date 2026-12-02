// SPDX-License-Identifier: BSD-2-Clause-Patent
// GCC/TCSR facts used by the uke USB2 warm handoff. Sources:
//   - Linux drivers/clk/qcom/gcc-cliffs.c (GPL-2.0), branch/reset definitions
//   - Linux drivers/clk/qcom/tcsrcc-pineapple.c (GPL-2.0), TCSR_USB2_CLKREF_EN
//   - Linux drivers/clk/qcom/gdsc-regulator-uke.c (GPL-2.0), GDSCR bits
//   - stock uke DT clock/reset phandles and the uke-mainline USB2 overlay
// The driver writes only branch gates, the two resets and the GDSC; it does not
// reprogram the RCG rate sources. ABL/UEFI is expected to have selected the
// core clock rate (the OEM DT documents 133/200/66.6 MHz rates).
#ifndef UKE_USB_GCC_H
#define UKE_USB_GCC_H

#include "UkeUsbBoard.h"

// GCC_USB30_PRIM_BCR (reset ID 19): bit 0, 1 = assert, 0 = deassert.
#define UKE_USB_GCC_USB30_BCR          (UKE_USB_GCC_BASE + 0x39000ULL)
// GCC_QUSB2PHY_PRIM_BCR (reset ID 15): eUSB2 PHY reset.
#define UKE_USB_GCC_QUSB2PHY_BCR       (UKE_USB_GCC_BASE + 0x12000ULL)
// QMP USB3-DP PHY resets from gcc-cliffs.c.  The first reset covers the
// USB3 PHY lane block; the second covers the common DP/USB3 block.
#define UKE_USB_GCC_USB3_PHY_PRIM_BCR  (UKE_USB_GCC_BASE + 0x50000ULL)
#define UKE_USB_GCC_DP_PHY_PRIM_BCR    (UKE_USB_GCC_BASE + 0x50008ULL)

// clk_branch enable registers, all bit 0 (gcc-cliffs.c).
#define UKE_USB_GCC_MASTER_CLK_EN      (UKE_USB_GCC_BASE + 0x39018ULL) // core_clk
#define UKE_USB_GCC_SLEEP_CLK_EN       (UKE_USB_GCC_BASE + 0x39024ULL) // sleep_clk
#define UKE_USB_GCC_UTMI_CLK_EN        (UKE_USB_GCC_BASE + 0x39028ULL) // utmi_clk
#define UKE_USB_GCC_CFG_NOC_CLK_EN     (UKE_USB_GCC_BASE + 0x39088ULL) // iface_clk
#define UKE_USB_GCC_AGGRE_CLK_EN       (UKE_USB_GCC_BASE + 0x3908cULL) // bus_aggr_clk

// QMP USB3 clocks (DT clock-names: aux, ref, com_aux, usb3_pipe).
#define UKE_USB_GCC_USB3_PHY_AUX_CLK_EN     (UKE_USB_GCC_BASE + 0x39060ULL)
#define UKE_USB_GCC_USB3_PHY_COM_AUX_CLK_EN (UKE_USB_GCC_BASE + 0x39064ULL)
#define UKE_USB_GCC_USB3_PHY_PIPE_CLK_EN    (UKE_USB_GCC_BASE + 0x39068ULL)

// tcsrcc@1f40000 (the uke DT uses compatible qcom,pineapple-tcsrcc),
// tcsr_usb2_clkref_en enable_reg/halt_reg 0xb1118, bit 0 — absolute
// 0x1fb1118. The earlier 0x1f4b118 was an arithmetic slip (0x1f40000 +
// 0xb1118 was mis-summed as 0x1f4b118): that page is the ADSP ipc_hwmutex
// region per the stock DT, so the write there was harmless and the read
// hung the tablet — and the USB2 reference-clock gate was never actually
// enabled, which is why the PHY's internal APB bridge stayed dead (usbbr4).
#define UKE_USB_TCSR_USB2_CLKREF_EN    0x01fb1118ULL
#define UKE_USB_TCSR_USB2_CLKREF_PAGE  0x01fb1000ULL
#define UKE_USB_TCSR_USB2_CLKREF_OFF   0x118U

#define UKE_USB_GCC_BRANCH_ENABLE      0x00000001U
#define UKE_USB_GCC_RESET_ASSERT       0x00000001U

// QUPv3 wrapper 0 / serial engine 0 clock handoff. The Linux clock provider
// uses the TCXO parent (19.2 MHz) for the 400 kHz GENI-I2C profile.
#define UKE_USB_QUP0_SE0_RCG_CMD       0x00018010U
#define UKE_USB_QUP0_SE0_RCG_CFG       0x00018014U
#define UKE_USB_QUP0_SE0_RCG_HALT      0x00018004U
#define UKE_USB_QUP0_BRANCH_ENABLE     0x00052008U
#define UKE_USB_QUP0_CORE_2X_BIT       (1U << 18)
#define UKE_USB_QUP0_CORE_BIT          (1U << 19)
#define UKE_USB_QUP0_M_AHB_BIT         (1U << 20)
#define UKE_USB_QUP0_S_AHB_BIT         (1U << 21)
#define UKE_USB_QUP0_SE0_BIT           (1U << 22)

// GDSCR bits (gdsc-regulator-uke.c).
#define UKE_USB_GDSCR_SW_COLLAPSE      (1U << 0)
#define UKE_USB_GDSCR_HW_CONTROL       (1U << 1)
#define UKE_USB_GDSCR_SW_OVERRIDE      (1U << 2)
#define UKE_USB_GDSCR_RETAIN_FF        (1U << 11)
#define UKE_USB_GDSCR_CFG_POWER_DOWN   (1U << 15)
#define UKE_USB_GDSCR_CFG_POWER_UP     (1U << 16)
#define UKE_USB_GDSC_TIMEOUT_US        1500U

#endif /* UKE_USB_GCC_H */
