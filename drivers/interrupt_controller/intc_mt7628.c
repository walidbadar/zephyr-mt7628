/*
 * SPDX-FileCopyrightText: 2026 Muhammad Waleed Badar
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#define DT_DRV_COMPAT mediatek_mt7628_intc

#include <zephyr/device.h>
#include <zephyr/devicetree/interrupt_controller.h>
#include <zephyr/irq.h>
#include <zephyr/irq_nextlevel.h>
#include <zephyr/sw_isr_table.h>
#include <zephyr/sys/sys_io.h>
#include <zephyr/sys/util.h>

#define INTC_FIQ_SEL  0x6c
#define INTC_IRQ_MASK 0x70
#define INTC_MASK_CLR 0x78
#define INTC_MASK_SET 0x80
#define INTC_IRQ_STAT 0x9c

/* Bit of the mask registers that enables the output to the CPU */
#define INTC_GLOBAL BIT(31)

struct intc_mt7628_config {
	mem_addr_t base;
	uint32_t isr_table_offset;
};

static void intc_mt7628_isr(const struct device *dev)
{
	const struct intc_mt7628_config *cfg = dev->config;
	uint32_t pending = sys_read32(cfg->base + INTC_IRQ_STAT);

	while (pending != 0) {
		uint32_t line = find_lsb_set(pending) - 1;
		const struct _isr_table_entry *entry = &_sw_isr_table[cfg->isr_table_offset + line];

		pending &= ~BIT(line);
		entry->isr(entry->arg);
	}
}

static void intc_mt7628_irq_enable(const struct device *dev, unsigned int irq)
{
	const struct intc_mt7628_config *cfg = dev->config;

	sys_write32(BIT(irq), cfg->base + INTC_MASK_SET);
}

static void intc_mt7628_irq_disable(const struct device *dev, unsigned int irq)
{
	const struct intc_mt7628_config *cfg = dev->config;

	sys_write32(BIT(irq), cfg->base + INTC_MASK_CLR);
}

static unsigned int intc_mt7628_get_state(const struct device *dev)
{
	const struct intc_mt7628_config *cfg = dev->config;

	return (sys_read32(cfg->base + INTC_IRQ_MASK) & ~INTC_GLOBAL) != 0;
}

static int intc_mt7628_get_line_state(const struct device *dev, unsigned int irq)
{
	const struct intc_mt7628_config *cfg = dev->config;

	return (sys_read32(cfg->base + INTC_IRQ_MASK) & BIT(irq)) != 0;
}

static int intc_mt7628_init(const struct device *dev)
{
	const struct intc_mt7628_config *cfg = dev->config;

	/* Mask every line and route all of them to the IRQ output */
	sys_write32(~0U, cfg->base + INTC_MASK_CLR);
	sys_write32(0, cfg->base + INTC_FIQ_SEL);
	sys_write32(INTC_GLOBAL, cfg->base + INTC_MASK_SET);

	/* The line of the CPU is enabled in soc_early_init_hook() */
	IRQ_CONNECT(DT_INST_IRQN(0), 0, intc_mt7628_isr, DEVICE_DT_INST_GET(0), 0);

	return 0;
}

static const struct irq_next_level_api intc_mt7628_api = {
	.intr_enable = intc_mt7628_irq_enable,
	.intr_disable = intc_mt7628_irq_disable,
	.intr_get_state = intc_mt7628_get_state,
	.intr_get_line_state = intc_mt7628_get_line_state,
};

static const struct intc_mt7628_config intc_mt7628_config_0 = {
	.base = DT_INST_REG_ADDR(0),
	.isr_table_offset = INTC_INST_ISR_TBL_OFFSET(0),
};

IRQ_PARENT_ENTRY_DEFINE(intc_mt7628_0, DEVICE_DT_INST_GET(0), DT_INST_IRQN(0),
			INTC_INST_ISR_TBL_OFFSET(0), DT_INST_INTC_GET_AGGREGATOR_LEVEL(0));

DEVICE_DT_INST_DEFINE(0, intc_mt7628_init, NULL, NULL, &intc_mt7628_config_0, PRE_KERNEL_1,
		      CONFIG_INTC_INIT_PRIORITY, &intc_mt7628_api);
