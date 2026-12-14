/*
 * SPDX-FileCopyrightText: 2026 Muhammad Waleed Badar
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef ZEPHYR_SOC_MEDIATEK_MT7628_SOC_H_
#define ZEPHYR_SOC_MEDIATEK_MT7628_SOC_H_

#include <zephyr/types.h>

#define MIPS_MACHINE_TIMER_IRQ      7  /* Machine Timer Interrupt */

/*
 * The SoC has no MMU and Zephyr runs in KSEG0. The uncached alias of an
 * address is in KSEG1 and the physical address drops the segment bits.
 */
#define KSEG1_ADDR(addr) ((mem_addr_t)(addr) | 0x20000000U)
#define PHYS_ADDR(addr)  ((uint32_t)(uintptr_t)(addr) & 0x1fffffffU)

#endif /* ZEPHYR_SOC_MEDIATEK_MT7628_SOC_H_ */
