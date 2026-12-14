/*
 * SPDX-FileCopyrightText: 2026 Muhammad Waleed Badar
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef ZEPHYR_SOC_MEDIATEK_MT7628_MIPS_CACHE_H_
#define ZEPHYR_SOC_MEDIATEK_MT7628_MIPS_CACHE_H_

#include <stddef.h>
#include <stdint.h>

#include <zephyr/sys/util.h>
#include <zephyr/toolchain.h>

/* CP0 Config1 fields */
#define CONF1_DA_MASK  0x00000380U
#define CONF1_DA_SHIFT 7
#define CONF1_DL_MASK  0x00001c00U
#define CONF1_DL_SHIFT 10
#define CONF1_DS_MASK  0x0000e000U
#define CONF1_DS_SHIFT 13
#define CONF1_IA_MASK  0x00070000U
#define CONF1_IA_SHIFT 16
#define CONF1_IL_MASK  0x00380000U
#define CONF1_IL_SHIFT 19
#define CONF1_IS_MASK  0x01c00000U
#define CONF1_IS_SHIFT 22

/* CACHE instruction operations */
#define CACHE_INDEX_INVALIDATE_I    0x00
#define CACHE_INDEX_WRITEBACK_INV_D 0x01
#define CACHE_HIT_INVALIDATE_I      0x10
#define CACHE_HIT_INVALIDATE_D      0x11
#define CACHE_HIT_WRITEBACK_INV_D   0x15
#define CACHE_HIT_WRITEBACK_D       0x19

#define mips_cache_op(op, addr)                                                                    \
	__asm__ __volatile__("cache\t" STRINGIFY(op) ", 0(%0)\n" : : "r"(addr) : "memory")

#define mips_sync() __asm__ __volatile__("sync\n" : : : "memory")

static inline uint32_t read_c0_config1(void)
{
	uint32_t val;

	__asm__ __volatile__("mfc0\t%0, $16, 1\n" : "=r"(val));

	return val;
}

/* Line size from a CP0 Config1 field: 0 means no cache, otherwise 2 << n bytes */
static inline size_t mips_cache_line_size(uint32_t field)
{
	return (field == 0U) ? 0U : ((size_t)2U << field);
}

static inline size_t mips_dcache_line_size(void)
{
	return mips_cache_line_size((read_c0_config1() & CONF1_DL_MASK) >> CONF1_DL_SHIFT);
}

static inline size_t mips_icache_line_size(void)
{
	return mips_cache_line_size((read_c0_config1() & CONF1_IL_MASK) >> CONF1_IL_SHIFT);
}

/* Write the lines of a range back to memory and invalidate them */
static inline void mips_dcache_flush_and_invd_range(uintptr_t start, size_t size)
{
	size_t line = mips_dcache_line_size();

	if (line == 0U) {
		return;
	}

	for (uintptr_t addr = ROUND_DOWN(start, line); addr < (start + size); addr += line) {
		mips_cache_op(CACHE_HIT_WRITEBACK_INV_D, addr);
	}

	mips_sync();
}

static inline void mips_icache_invd_range(uintptr_t start, size_t size)
{
	size_t line = mips_icache_line_size();

	if (line == 0U) {
		return;
	}

	for (uintptr_t addr = ROUND_DOWN(start, line); addr < (start + size); addr += line) {
		mips_cache_op(CACHE_HIT_INVALIDATE_I, addr);
	}

	mips_sync();
}

#endif /* ZEPHYR_SOC_MEDIATEK_MT7628_MIPS_CACHE_H_ */
