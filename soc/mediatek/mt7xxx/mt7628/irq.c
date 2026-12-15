/*
 * SPDX-FileCopyrightText: 2026 Muhammad Waleed Badar
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * The MIPS port enables and disables the lines of the CPU only. The linker
 * wraps its functions with these, which pass the lines of the interrupt
 * controller on to its driver, so that drivers that call irq_enable() work
 * behind it.
 */

#include <zephyr/device.h>
#include <zephyr/devicetree.h>
#include <zephyr/irq.h>
#include <zephyr/irq_multilevel.h>
#include <zephyr/irq_nextlevel.h>

void __real_arch_irq_enable(unsigned int irq);
void __real_arch_irq_disable(unsigned int irq);
int __real_arch_irq_is_enabled(unsigned int irq);

static const struct device *const intc = DEVICE_DT_GET(DT_NODELABEL(intc));

void __wrap_arch_irq_enable(unsigned int irq)
{
	if (irq_get_level(irq) == 1U) {
		__real_arch_irq_enable(irq);
	} else {
		irq_enable_next_level(intc, irq_from_level_2(irq));
	}
}

void __wrap_arch_irq_disable(unsigned int irq)
{
	if (irq_get_level(irq) == 1U) {
		__real_arch_irq_disable(irq);
	} else {
		irq_disable_next_level(intc, irq_from_level_2(irq));
	}
}

int __wrap_arch_irq_is_enabled(unsigned int irq)
{
	if (irq_get_level(irq) == 1U) {
		return __real_arch_irq_is_enabled(irq);
	}

	return irq_line_is_enabled_next_level(intc, irq_from_level_2(irq));
}
