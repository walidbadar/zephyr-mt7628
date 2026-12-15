/*
 * SPDX-FileCopyrightText: 2026 Muhammad Waleed Badar
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/devicetree.h>
#include <zephyr/irq.h>
#include <zephyr/platform/hooks.h>

#include "mips_cache.h"

#define EXC_VECTOR_START 0x80000180U
#define EXC_VECTOR_SIZE  0x80U

/*
 * The arch code copies the exception vector through the data cache, while
 * the CPU fetches it through the instruction cache.
 */
void soc_early_init_hook(void)
{
	mips_dcache_flush_and_invd_range(EXC_VECTOR_START, EXC_VECTOR_SIZE);
	mips_icache_invd_range(EXC_VECTOR_START, EXC_VECTOR_SIZE);

	/*
	 * A thread keeps the interrupt mask it was created with, so a line
	 * enabled by a driver later stays masked in the threads that already
	 * exist. Unmask the lines of the drivers before any thread is
	 * created.
	 */
#if DT_NODE_HAS_STATUS_OKAY(DT_NODELABEL(intc))
	irq_enable(DT_IRQN(DT_NODELABEL(intc)));
#endif
#if DT_NODE_HAS_STATUS_OKAY(DT_NODELABEL(ethernet))
	irq_enable(DT_IRQN(DT_NODELABEL(ethernet)));
#endif
#if DT_NODE_HAS_STATUS_OKAY(DT_NODELABEL(wmac))
	irq_enable(DT_IRQN(DT_NODELABEL(wmac)));
#endif
}
