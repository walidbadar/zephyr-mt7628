/*
 * SPDX-FileCopyrightText: 2026 Muhammad Waleed Badar
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#define DT_DRV_COMPAT mediatek_mt7628_gdma

#include <errno.h>
#include <soc.h>
#include <zephyr/device.h>
#include <zephyr/drivers/dma.h>
#include <zephyr/irq.h>
#include <zephyr/irq_nextlevel.h>
#include <zephyr/kernel.h>
#include <zephyr/sys/atomic.h>
#include <zephyr/sys/sys_io.h>
#include <zephyr/sys/util.h>

#include <zephyr/logging/log.h>
LOG_MODULE_REGISTER(dma_mt7628, CONFIG_DMA_LOG_LEVEL);

/* Registers of a channel */
#define GDMA_SA(ch) (0x00 + (ch) * 0x10)
#define GDMA_DA(ch) (0x04 + (ch) * 0x10)

#define GDMA_CT0(ch)            (0x08 + (ch) * 0x10)
#define GDMA_CT0_BYTE_CNT       GENMASK(31, 16)
#define GDMA_CT0_SRC_ADDR_FIXED BIT(7)
#define GDMA_CT0_DST_ADDR_FIXED BIT(6)
#define GDMA_CT0_BURST_SIZE     GENMASK(5, 3)
#define GDMA_CT0_DONE_INT_EN    BIT(2)
/* Cleared by the controller at the end of the transfer */
#define GDMA_CT0_CH_EN          BIT(1)
#define GDMA_CT0_SW_MODE_EN     BIT(0)

#define GDMA_CT1(ch)             (0x0c + (ch) * 0x10)
#define GDMA_CT1_SRC_REQ         GENMASK(21, 16)
#define GDMA_CT1_DST_REQ         GENMASK(13, 8)
#define GDMA_CT1_NEXT_CH         GENMASK(7, 3)
#define GDMA_CT1_COHERENT_INT_EN BIT(2)

/* One bit per channel, cleared by writing it */
#define GDMA_UNMASK_INT 0x200
#define GDMA_DONE_INT   0x204

/* All channels take turns */
#define GDMA_GCT          0x220
#define GDMA_GCT_ARBIT_RR BIT(0)

/* Bit of the controller in the clock and reset registers */
#define SYSC_GDMA BIT(14)

/* DMA request of a memory, which is always ready */
#define GDMA_REQ_MEMORY 32U

#define GDMA_CHANNELS DT_INST_PROP(0, dma_channels)

/* A transfer counts its bytes in 16 bits and moves whole words */
#define GDMA_WORD_SIZE 4U
#define GDMA_MAX_SIZE  0xfffcU

#define GDMA_MAX_BURST 16U

#define GDMA_RESET_USEC 10U

struct dma_mt7628_config {
	mem_addr_t base;
	mem_addr_t clkcfg1;
	mem_addr_t rstctl;
	const struct device *intc;
	uint32_t irq;
};

struct dma_mt7628_channel {
	uint32_t src;
	uint32_t dst;
	uint32_t ct0;
	uint32_t ct1;
	enum dma_channel_direction dir;
	dma_callback_t callback;
	void *user_data;
	bool configured;
};

struct dma_mt7628_data {
	/* Must be first: the DMA subsystem finds it through the device */
	struct dma_context ctx;
	ATOMIC_DEFINE(requested, GDMA_CHANNELS);
	struct dma_mt7628_channel channels[GDMA_CHANNELS];
};

static bool dma_mt7628_size_valid(uint32_t size)
{
	return size != 0U && size <= GDMA_MAX_SIZE && size % GDMA_WORD_SIZE == 0U;
}

static bool dma_mt7628_busy(const struct device *dev, uint32_t channel)
{
	const struct dma_mt7628_config *cfg = dev->config;

	return (sys_read32(cfg->base + GDMA_CT0(channel)) & GDMA_CT0_CH_EN) != 0U;
}

static int dma_mt7628_check(const struct dma_config *dma_cfg)
{
	const struct dma_block_config *block = dma_cfg->head_block;

	if (dma_cfg->block_count != 1U || block == NULL ||
	    !dma_mt7628_size_valid(block->block_size)) {
		LOG_ERR("One block of at most %u bytes in words is supported", GDMA_MAX_SIZE);
		return -EINVAL;
	}

	if (dma_cfg->source_data_size != GDMA_WORD_SIZE ||
	    dma_cfg->dest_data_size != GDMA_WORD_SIZE) {
		LOG_ERR("Only words of 32 bits are supported");
		return -EINVAL;
	}

	return 0;
}

/* Fill the fields that depend on the direction of the transfer */
static int dma_mt7628_set_direction(struct dma_mt7628_channel *chan,
				    const struct dma_config *dma_cfg)
{
	uint32_t src_req = GDMA_REQ_MEMORY;
	uint32_t dst_req = GDMA_REQ_MEMORY;

	switch (dma_cfg->channel_direction) {
	case MEMORY_TO_PERIPHERAL:
		chan->ct0 |= GDMA_CT0_DST_ADDR_FIXED;
		dst_req = dma_cfg->dma_slot;
		break;
	case PERIPHERAL_TO_MEMORY:
		chan->ct0 |= GDMA_CT0_SRC_ADDR_FIXED;
		chan->ct1 |= GDMA_CT1_COHERENT_INT_EN;
		src_req = dma_cfg->dma_slot;
		break;
	case MEMORY_TO_MEMORY:
		chan->ct0 |= GDMA_CT0_SW_MODE_EN;
		chan->ct1 |= GDMA_CT1_COHERENT_INT_EN;
		break;
	default:
		return -ENOTSUP;
	}

	chan->ct1 |= FIELD_PREP(GDMA_CT1_SRC_REQ, src_req) | FIELD_PREP(GDMA_CT1_DST_REQ, dst_req);
	chan->dir = dma_cfg->channel_direction;

	return 0;
}

static int dma_mt7628_config(const struct device *dev, uint32_t channel, struct dma_config *dma_cfg)
{
	struct dma_mt7628_data *data = dev->data;
	struct dma_mt7628_channel *chan;
	uint32_t burst;
	int ret;

	if (channel >= GDMA_CHANNELS) {
		return -EINVAL;
	}

	ret = dma_mt7628_check(dma_cfg);
	if (ret < 0) {
		return ret;
	}

	/* Words in a burst: 1, 2, 4, 8 or 16 */
	burst = MAX(dma_cfg->source_burst_length, 1U);
	if (!IS_POWER_OF_TWO(burst) || burst > GDMA_MAX_BURST) {
		return -EINVAL;
	}

	if (dma_mt7628_busy(dev, channel)) {
		return -EBUSY;
	}

	chan = &data->channels[channel];

	chan->ct0 = FIELD_PREP(GDMA_CT0_BYTE_CNT, dma_cfg->head_block->block_size) |
		    FIELD_PREP(GDMA_CT0_BURST_SIZE, LOG2(burst)) | GDMA_CT0_DONE_INT_EN |
		    GDMA_CT0_CH_EN;
	/* A channel that names itself as the next one is not chained */
	chan->ct1 = FIELD_PREP(GDMA_CT1_NEXT_CH, channel);

	ret = dma_mt7628_set_direction(chan, dma_cfg);
	if (ret < 0) {
		return ret;
	}

	chan->src = dma_cfg->head_block->source_address;
	chan->dst = dma_cfg->head_block->dest_address;
	chan->callback = dma_cfg->dma_callback;
	chan->user_data = dma_cfg->user_data;
	chan->configured = true;

	return 0;
}

static int dma_mt7628_reload(const struct device *dev, uint32_t channel, uint32_t src, uint32_t dst,
			     size_t size)
{
	struct dma_mt7628_data *data = dev->data;
	struct dma_mt7628_channel *chan;

	if (channel >= GDMA_CHANNELS || !dma_mt7628_size_valid(size)) {
		return -EINVAL;
	}

	chan = &data->channels[channel];
	if (!chan->configured) {
		return -EINVAL;
	}

	chan->src = src;
	chan->dst = dst;
	chan->ct0 &= ~GDMA_CT0_BYTE_CNT;
	chan->ct0 |= FIELD_PREP(GDMA_CT0_BYTE_CNT, size);

	return 0;
}

static int dma_mt7628_start(const struct device *dev, uint32_t channel)
{
	const struct dma_mt7628_config *cfg = dev->config;
	struct dma_mt7628_data *data = dev->data;
	struct dma_mt7628_channel *chan;

	if (channel >= GDMA_CHANNELS) {
		return -EINVAL;
	}

	chan = &data->channels[channel];
	if (!chan->configured) {
		return -EINVAL;
	}

	if (dma_mt7628_busy(dev, channel)) {
		return -EBUSY;
	}

	/* The controller takes physical addresses */
	sys_write32(PHYS_ADDR(chan->src), cfg->base + GDMA_SA(channel));
	sys_write32(PHYS_ADDR(chan->dst), cfg->base + GDMA_DA(channel));
	sys_write32(chan->ct1, cfg->base + GDMA_CT1(channel));
	sys_write32(chan->ct0, cfg->base + GDMA_CT0(channel));

	return 0;
}

static int dma_mt7628_stop(const struct device *dev, uint32_t channel)
{
	const struct dma_mt7628_config *cfg = dev->config;

	if (channel >= GDMA_CHANNELS) {
		return -EINVAL;
	}

	sys_write32(0, cfg->base + GDMA_CT0(channel));
	sys_write32(BIT(channel), cfg->base + GDMA_DONE_INT);

	return 0;
}

static int dma_mt7628_get_status(const struct device *dev, uint32_t channel,
				 struct dma_status *status)
{
	struct dma_mt7628_data *data = dev->data;

	if (channel >= GDMA_CHANNELS) {
		return -EINVAL;
	}

	status->busy = dma_mt7628_busy(dev, channel);
	status->dir = data->channels[channel].dir;

	return 0;
}

static void dma_mt7628_isr(const struct device *dev)
{
	const struct dma_mt7628_config *cfg = dev->config;
	struct dma_mt7628_data *data = dev->data;
	uint32_t failed = sys_read32(cfg->base + GDMA_UNMASK_INT);
	uint32_t done = sys_read32(cfg->base + GDMA_DONE_INT);
	uint32_t pending = failed | done;

	sys_write32(failed, cfg->base + GDMA_UNMASK_INT);
	sys_write32(done, cfg->base + GDMA_DONE_INT);

	while (pending != 0U) {
		uint32_t channel = find_lsb_set(pending) - 1;
		struct dma_mt7628_channel *chan = &data->channels[channel];
		int status = (failed & BIT(channel)) != 0U ? -EIO : DMA_STATUS_COMPLETE;

		pending &= ~BIT(channel);

		if (channel < GDMA_CHANNELS && chan->callback != NULL) {
			chan->callback(dev, chan->user_data, channel, status);
		}
	}
}

/* Enable the clock of the controller and reset it */
static void dma_mt7628_reset(const struct device *dev)
{
	const struct dma_mt7628_config *cfg = dev->config;

	sys_write32(sys_read32(cfg->clkcfg1) | SYSC_GDMA, cfg->clkcfg1);

	sys_write32(sys_read32(cfg->rstctl) | SYSC_GDMA, cfg->rstctl);
	k_busy_wait(GDMA_RESET_USEC);
	sys_write32(sys_read32(cfg->rstctl) & ~SYSC_GDMA, cfg->rstctl);
}

static int dma_mt7628_init(const struct device *dev)
{
	const struct dma_mt7628_config *cfg = dev->config;
	struct dma_mt7628_data *data = dev->data;

	if (!device_is_ready(cfg->intc)) {
		return -ENODEV;
	}

	data->ctx.magic = DMA_MAGIC;
	data->ctx.dma_channels = GDMA_CHANNELS;
	data->ctx.atomic = data->requested;

	dma_mt7628_reset(dev);
	sys_write32(GDMA_GCT_ARBIT_RR, cfg->base + GDMA_GCT);

	IRQ_CONNECT(DT_INST_IRQN(0), 0, dma_mt7628_isr, DEVICE_DT_INST_GET(0), 0);
	irq_enable_next_level(cfg->intc, cfg->irq);

	return 0;
}

static DEVICE_API(dma, dma_mt7628_api) = {
	.config = dma_mt7628_config,
	.reload = dma_mt7628_reload,
	.start = dma_mt7628_start,
	.stop = dma_mt7628_stop,
	.get_status = dma_mt7628_get_status,
};

static const struct dma_mt7628_config dma_mt7628_config_0 = {
	.base = DT_INST_REG_ADDR_BY_NAME(0, gdma),
	.clkcfg1 = DT_INST_REG_ADDR_BY_NAME(0, clkcfg1),
	.rstctl = DT_INST_REG_ADDR_BY_NAME(0, rstctl),
	.intc = DEVICE_DT_GET(DT_INST_IRQ_INTC(0)),
	.irq = DT_INST_IRQ(0, irq),
};

static struct dma_mt7628_data dma_mt7628_data_0;

DEVICE_DT_INST_DEFINE(0, dma_mt7628_init, NULL, &dma_mt7628_data_0, &dma_mt7628_config_0,
		      PRE_KERNEL_1, CONFIG_DMA_INIT_PRIORITY, &dma_mt7628_api);
