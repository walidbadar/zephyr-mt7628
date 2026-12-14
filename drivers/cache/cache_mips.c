/*
 * SPDX-FileCopyrightText: 2026 Muhammad Waleed Badar
 * SPDX-License-Identifier: Apache-2.0
 */

#include <errno.h>

#include <zephyr/drivers/cache.h>
#include <zephyr/sys/util.h>

#include <mips_cache.h>

/* Index operations take any address of an unmapped cached segment */
#define MIPS_KSEG0_BASE 0x80000000U

/* Sets per way from a CP0 Config1 field: 64 << n, or 32 for the value 7 */
static size_t cache_sets(uint32_t field)
{
	return (field == 7U) ? 32U : ((size_t)64U << field);
}

#ifdef CONFIG_DCACHE

static size_t dcache_size(void)
{
	uint32_t config1 = read_c0_config1();
	size_t sets = cache_sets((config1 & CONF1_DS_MASK) >> CONF1_DS_SHIFT);
	size_t ways = ((config1 & CONF1_DA_MASK) >> CONF1_DA_SHIFT) + 1U;

	return sets * ways * mips_dcache_line_size();
}

/* The cacheability of KSEG0 is set up by the boot loader */
void cache_data_enable(void)
{
}

void cache_data_disable(void)
{
}

int cache_data_flush_all(void)
{
	return cache_data_flush_and_invd_all();
}

/* Invalidating a line by index without writing it back needs the tag registers */
int cache_data_invd_all(void)
{
	return -ENOTSUP;
}

int cache_data_flush_and_invd_all(void)
{
	size_t line = mips_dcache_line_size();
	size_t size = dcache_size();

	if (line == 0U) {
		return 0;
	}

	for (uintptr_t addr = MIPS_KSEG0_BASE; addr < (MIPS_KSEG0_BASE + size); addr += line) {
		mips_cache_op(CACHE_INDEX_WRITEBACK_INV_D, addr);
	}

	mips_sync();

	return 0;
}

int cache_data_flush_range(void *start_addr, size_t size)
{
	uintptr_t start = (uintptr_t)start_addr;
	size_t line = mips_dcache_line_size();

	if (line == 0U) {
		return 0;
	}

	for (uintptr_t addr = ROUND_DOWN(start, line); addr < (start + size); addr += line) {
		mips_cache_op(CACHE_HIT_WRITEBACK_D, addr);
	}

	mips_sync();

	return 0;
}

int cache_data_invd_range(void *start_addr, size_t size)
{
	uintptr_t start = (uintptr_t)start_addr;
	uintptr_t end = start + size;
	size_t line = mips_dcache_line_size();

	if (line == 0U) {
		return 0;
	}

	/* A line shared with other data is written back before it is invalidated */
	if (!IS_ALIGNED(start, line)) {
		start = ROUND_DOWN(start, line);
		mips_cache_op(CACHE_HIT_WRITEBACK_INV_D, start);
		start += line;
	}

	if (!IS_ALIGNED(end, line) && (end > start)) {
		end = ROUND_DOWN(end, line);
		mips_cache_op(CACHE_HIT_WRITEBACK_INV_D, end);
	}

	for (uintptr_t addr = start; addr < end; addr += line) {
		mips_cache_op(CACHE_HIT_INVALIDATE_D, addr);
	}

	mips_sync();

	return 0;
}

int cache_data_flush_and_invd_range(void *start_addr, size_t size)
{
	mips_dcache_flush_and_invd_range((uintptr_t)start_addr, size);

	return 0;
}

size_t cache_data_line_size_get(void)
{
	return mips_dcache_line_size();
}

#endif /* CONFIG_DCACHE */

#ifdef CONFIG_ICACHE

static size_t icache_size(void)
{
	uint32_t config1 = read_c0_config1();
	size_t sets = cache_sets((config1 & CONF1_IS_MASK) >> CONF1_IS_SHIFT);
	size_t ways = ((config1 & CONF1_IA_MASK) >> CONF1_IA_SHIFT) + 1U;

	return sets * ways * mips_icache_line_size();
}

/* The cacheability of KSEG0 is set up by the boot loader */
void cache_instr_enable(void)
{
}

void cache_instr_disable(void)
{
}

int cache_instr_flush_all(void)
{
	return cache_instr_invd_all();
}

int cache_instr_invd_all(void)
{
	size_t line = mips_icache_line_size();
	size_t size = icache_size();

	if (line == 0U) {
		return 0;
	}

	for (uintptr_t addr = MIPS_KSEG0_BASE; addr < (MIPS_KSEG0_BASE + size); addr += line) {
		mips_cache_op(CACHE_INDEX_INVALIDATE_I, addr);
	}

	mips_sync();

	return 0;
}

int cache_instr_flush_and_invd_all(void)
{
	return cache_instr_invd_all();
}

int cache_instr_flush_range(void *start_addr, size_t size)
{
	return cache_instr_invd_range(start_addr, size);
}

int cache_instr_invd_range(void *start_addr, size_t size)
{
	mips_icache_invd_range((uintptr_t)start_addr, size);

	return 0;
}

int cache_instr_flush_and_invd_range(void *start_addr, size_t size)
{
	return cache_instr_invd_range(start_addr, size);
}

size_t cache_instr_line_size_get(void)
{
	return mips_icache_line_size();
}

#endif /* CONFIG_ICACHE */
