/*
 * SPDX-FileCopyrightText: 2026 Muhammad Waleed Badar
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#define DT_DRV_COMPAT mediatek_mt7628_i2s

#include <errno.h>
#include <string.h>
#include <zephyr/cache.h>
#include <zephyr/device.h>
#include <zephyr/drivers/clock_control.h>
#include <zephyr/drivers/dma.h>
#include <zephyr/drivers/i2s.h>
#include <zephyr/drivers/pinctrl.h>
#include <zephyr/kernel.h>
#include <zephyr/sys/sys_io.h>
#include <zephyr/sys/util.h>

#include <zephyr/logging/log.h>
LOG_MODULE_REGISTER(i2s_mt7628, CONFIG_I2S_LOG_LEVEL);

/* Clearing I2S_CFG0_EN puts every register of the controller back to its reset value */
#define I2S_CFG0          0x00
#define I2S_CFG0_EN       BIT(31)
#define I2S_CFG0_DMA_EN   BIT(30)
/* Samples are little endian in memory */
#define I2S_CFG0_FMT_LE   BIT(29)
#define I2S_CFG0_TX_EN    BIT(24)
#define I2S_CFG0_SLAVE    BIT(16)
/* Words in a FIFO at which the DMA controller is asked to serve it */
#define I2S_CFG0_RX_THRES GENMASK(15, 12)
#define I2S_CFG0_TX_THRES GENMASK(7, 4)

/* Transmit FIFO */
#define I2S_WREG 0x10

#define I2S_CFG1        0x18
#define I2S_CFG1_LEFT_J BIT(0)

/* Bit clock = clock / (2 * (DIVINT + DIVCMP / 512)) */
#define I2S_DIVCMP       0x20
#define I2S_DIVCMP_CLKEN BIT(31)
#define I2S_DIVCMP_MASK  GENMASK(8, 0)
#define I2S_DIVCMP_BITS  9U

#define I2S_DIVINT      0x24
#define I2S_DIVINT_MASK GENMASK(9, 0)

/* Bit of the controller in the clock and reset registers */
#define SYSC_I2S BIT(17)

#define I2S_FIFO_THRES 4U

#define I2S_WORD_SIZE  16U
#define I2S_CHANNELS   2U
/* A word of the FIFO holds a sample of each channel */
#define I2S_FRAME_SIZE 4U

/* A DMA transfer counts its bytes in 16 bits */
#define I2S_MAX_BLOCK_SIZE 0xfffcU

#define I2S_RESET_USEC 10U

struct i2s_mt7628_config {
	mem_addr_t base;
	mem_addr_t clkcfg1;
	mem_addr_t rstctl;
	const struct device *clk_dev;
	const struct device *dma_dev;
	uint32_t dma_channel;
	uint32_t dma_slot;
	const struct pinctrl_dev_config *pincfg;
};

struct i2s_mt7628_block {
	void *mem;
	size_t size;
};

struct i2s_mt7628_data {
	struct k_spinlock lock;
	struct i2s_config cfg;
	enum i2s_state state;
	/* Stop after the block that is being sent */
	bool last_block;
	struct i2s_mt7628_block current;
	struct k_msgq queue;
	char queue_buf[CONFIG_I2S_MT7628_TX_BLOCK_COUNT * sizeof(struct i2s_mt7628_block)];
	uint32_t cfg0;
	uint32_t cfg1;
	uint32_t divint;
	uint32_t divcmp;
};

static void i2s_mt7628_dma_callback(const struct device *dma_dev, void *user_data, uint32_t channel,
				    int status);

static int i2s_mt7628_send(const struct device *dev, const struct i2s_mt7628_block *block)
{
	const struct i2s_mt7628_config *cfg = dev->config;
	struct dma_block_config dma_block = {
		.source_address = (uint32_t)(uintptr_t)block->mem,
		.dest_address = cfg->base + I2S_WREG,
		.block_size = block->size,
		.dest_addr_adj = DMA_ADDR_ADJ_NO_CHANGE,
	};
	struct dma_config dma_cfg = {
		.dma_slot = cfg->dma_slot,
		.channel_direction = MEMORY_TO_PERIPHERAL,
		.source_data_size = sizeof(uint32_t),
		.dest_data_size = sizeof(uint32_t),
		.source_burst_length = 1,
		.dest_burst_length = 1,
		.block_count = 1,
		.head_block = &dma_block,
		.user_data = (void *)dev,
		.dma_callback = i2s_mt7628_dma_callback,
	};
	int ret;

	/* The DMA controller reads the memory, not the data cache */
	sys_cache_data_flush_range(block->mem, block->size);

	ret = dma_config(cfg->dma_dev, cfg->dma_channel, &dma_cfg);
	if (ret < 0) {
		return ret;
	}

	return dma_start(cfg->dma_dev, cfg->dma_channel);
}

static void i2s_mt7628_disable(const struct device *dev)
{
	const struct i2s_mt7628_config *cfg = dev->config;

	(void)dma_stop(cfg->dma_dev, cfg->dma_channel);
	sys_write32(0, cfg->base + I2S_CFG0);
}

static void i2s_mt7628_free_current(struct i2s_mt7628_data *data)
{
	if (data->current.mem != NULL) {
		k_mem_slab_free(data->cfg.mem_slab, data->current.mem);
		data->current.mem = NULL;
	}
}

static void i2s_mt7628_drop_queue(struct i2s_mt7628_data *data)
{
	struct i2s_mt7628_block block;

	while (k_msgq_get(&data->queue, &block, K_NO_WAIT) == 0) {
		k_mem_slab_free(data->cfg.mem_slab, block.mem);
	}
}

static bool i2s_mt7628_active(const struct i2s_mt7628_data *data)
{
	return data->state == I2S_STATE_RUNNING || data->state == I2S_STATE_STOPPING;
}

/* Start the block that follows the one that was sent and return the new state */
static enum i2s_state i2s_mt7628_next_block(const struct device *dev, int status)
{
	struct i2s_mt7628_data *data = dev->data;
	bool draining = data->state == I2S_STATE_STOPPING;

	if (status < 0) {
		return I2S_STATE_ERROR;
	}

	if (data->last_block) {
		return I2S_STATE_READY;
	}

	if (k_msgq_get(&data->queue, &data->current, K_NO_WAIT) != 0) {
		/* An empty queue ends a drain and is an underrun otherwise */
		return draining ? I2S_STATE_READY : I2S_STATE_ERROR;
	}

	if (i2s_mt7628_send(dev, &data->current) < 0) {
		i2s_mt7628_free_current(data);
		return I2S_STATE_ERROR;
	}

	return data->state;
}

/* A block has been sent */
static void i2s_mt7628_dma_callback(const struct device *dma_dev, void *user_data, uint32_t channel,
				    int status)
{
	const struct device *dev = user_data;
	struct i2s_mt7628_data *data = dev->data;
	k_spinlock_key_t key = k_spin_lock(&data->lock);

	ARG_UNUSED(dma_dev);
	ARG_UNUSED(channel);

	/* Nothing to do when a trigger stopped the transmission in the meantime */
	if (i2s_mt7628_active(data)) {
		i2s_mt7628_free_current(data);
		data->state = i2s_mt7628_next_block(dev, status);

		if (!i2s_mt7628_active(data)) {
			i2s_mt7628_disable(dev);
		}
	}

	k_spin_unlock(&data->lock, key);
}

static int i2s_mt7628_check(const struct i2s_config *i2s_cfg)
{
	bool bit_clk_target = (i2s_cfg->options & I2S_OPT_BIT_CLK_TARGET) != 0U;
	bool frame_clk_target = (i2s_cfg->options & I2S_OPT_FRAME_CLK_TARGET) != 0U;

	if (i2s_cfg->word_size != I2S_WORD_SIZE || i2s_cfg->channels != I2S_CHANNELS) {
		LOG_ERR("Only 16-bit stereo is supported");
		return -EINVAL;
	}

	if (i2s_cfg->block_size == 0U || i2s_cfg->block_size > I2S_MAX_BLOCK_SIZE ||
	    i2s_cfg->block_size % I2S_FRAME_SIZE != 0U) {
		return -EINVAL;
	}

	/* Both clocks come from the same side */
	if (bit_clk_target != frame_clk_target) {
		return -EINVAL;
	}

	if ((i2s_cfg->options & (I2S_OPT_LOOPBACK | I2S_OPT_PINGPONG)) != 0U) {
		return -EINVAL;
	}

	return 0;
}

/* Work out the dividers that give the bit clock */
static int i2s_mt7628_set_dividers(const struct device *dev, uint32_t bit_clk)
{
	const struct i2s_mt7628_config *cfg = dev->config;
	struct i2s_mt7628_data *data = dev->data;
	uint32_t clk_rate;
	uint64_t div;
	int ret;

	ret = clock_control_get_rate(cfg->clk_dev, NULL, &clk_rate);
	if (ret < 0) {
		return ret;
	}

	/* The divider, of which DIVCMP is the fraction */
	div = ((uint64_t)clk_rate << I2S_DIVCMP_BITS) / (2U * bit_clk);
	if ((div >> I2S_DIVCMP_BITS) == 0U || (div >> I2S_DIVCMP_BITS) > I2S_DIVINT_MASK) {
		return -EINVAL;
	}

	data->divint = div >> I2S_DIVCMP_BITS;
	data->divcmp = I2S_DIVCMP_CLKEN | (div & I2S_DIVCMP_MASK);

	return 0;
}

static int i2s_mt7628_configure(const struct device *dev, enum i2s_dir dir,
				const struct i2s_config *i2s_cfg)
{
	struct i2s_mt7628_data *data = dev->data;
	bool target = (i2s_cfg->options & I2S_OPT_BIT_CLK_TARGET) != 0U;
	int ret;

	if (dir != I2S_DIR_TX) {
		return -ENOSYS;
	}

	if (data->state != I2S_STATE_NOT_READY && data->state != I2S_STATE_READY) {
		return -EINVAL;
	}

	/* A frame clock of zero releases the controller */
	if (i2s_cfg->frame_clk_freq == 0U) {
		i2s_mt7628_drop_queue(data);
		data->state = I2S_STATE_NOT_READY;
		return 0;
	}

	ret = i2s_mt7628_check(i2s_cfg);
	if (ret < 0) {
		return ret;
	}

	switch (i2s_cfg->format) {
	case I2S_FMT_DATA_FORMAT_I2S:
		data->cfg1 = 0U;
		break;
	case I2S_FMT_DATA_FORMAT_LEFT_JUSTIFIED:
		data->cfg1 = I2S_CFG1_LEFT_J;
		break;
	default:
		return -EINVAL;
	}

	data->cfg0 = I2S_CFG0_EN | I2S_CFG0_DMA_EN | I2S_CFG0_FMT_LE |
		     FIELD_PREP(I2S_CFG0_RX_THRES, I2S_FIFO_THRES) |
		     FIELD_PREP(I2S_CFG0_TX_THRES, I2S_FIFO_THRES);

	if (target) {
		/* The clocks come from outside */
		data->cfg0 |= I2S_CFG0_SLAVE;
		data->divint = 0U;
		data->divcmp = 0U;
	} else {
		ret = i2s_mt7628_set_dividers(dev, i2s_cfg->frame_clk_freq * I2S_CHANNELS *
							   I2S_WORD_SIZE);
		if (ret < 0) {
			return ret;
		}
	}

	data->cfg = *i2s_cfg;
	data->state = I2S_STATE_READY;

	return 0;
}

static const struct i2s_config *i2s_mt7628_config_get(const struct device *dev, enum i2s_dir dir)
{
	struct i2s_mt7628_data *data = dev->data;

	if (dir != I2S_DIR_TX || data->state == I2S_STATE_NOT_READY) {
		return NULL;
	}

	return &data->cfg;
}

/* Send the first block of the queue. The registers were lost when the controller stopped. */
static int i2s_mt7628_start(const struct device *dev)
{
	const struct i2s_mt7628_config *cfg = dev->config;
	struct i2s_mt7628_data *data = dev->data;
	int ret;

	if (k_msgq_get(&data->queue, &data->current, K_NO_WAIT) != 0) {
		return -EIO;
	}

	sys_write32(data->cfg0, cfg->base + I2S_CFG0);
	sys_write32(data->cfg1, cfg->base + I2S_CFG1);
	sys_write32(data->divint, cfg->base + I2S_DIVINT);
	sys_write32(data->divcmp, cfg->base + I2S_DIVCMP);

	ret = i2s_mt7628_send(dev, &data->current);
	if (ret < 0) {
		i2s_mt7628_disable(dev);
		i2s_mt7628_free_current(data);
		return ret;
	}

	sys_write32(data->cfg0 | I2S_CFG0_TX_EN, cfg->base + I2S_CFG0);

	return 0;
}

static int i2s_mt7628_trigger(const struct device *dev, enum i2s_dir dir, enum i2s_trigger_cmd cmd)
{
	struct i2s_mt7628_data *data = dev->data;
	k_spinlock_key_t key;
	int ret = 0;

	if (dir != I2S_DIR_TX) {
		return -ENOSYS;
	}

	key = k_spin_lock(&data->lock);

	switch (cmd) {
	case I2S_TRIGGER_START:
		if (data->state != I2S_STATE_READY) {
			ret = -EIO;
			break;
		}

		ret = i2s_mt7628_start(dev);
		if (ret == 0) {
			data->last_block = false;
			data->state = I2S_STATE_RUNNING;
		}
		break;
	case I2S_TRIGGER_STOP:
	case I2S_TRIGGER_DRAIN:
		if (data->state != I2S_STATE_RUNNING) {
			ret = -EIO;
			break;
		}

		data->last_block = cmd == I2S_TRIGGER_STOP;
		data->state = I2S_STATE_STOPPING;
		break;
	case I2S_TRIGGER_DROP:
		if (data->state == I2S_STATE_NOT_READY) {
			ret = -EIO;
			break;
		}

		i2s_mt7628_disable(dev);
		i2s_mt7628_free_current(data);
		i2s_mt7628_drop_queue(data);
		data->state = I2S_STATE_READY;
		break;
	case I2S_TRIGGER_PREPARE:
		if (data->state != I2S_STATE_ERROR) {
			ret = -EIO;
			break;
		}

		i2s_mt7628_drop_queue(data);
		data->state = I2S_STATE_READY;
		break;
	default:
		ret = -EINVAL;
		break;
	}

	k_spin_unlock(&data->lock, key);

	return ret;
}

static int i2s_mt7628_read(const struct device *dev, void **mem_block, size_t *size)
{
	ARG_UNUSED(dev);
	ARG_UNUSED(mem_block);
	ARG_UNUSED(size);

	return -ENOSYS;
}

static int i2s_mt7628_write(const struct device *dev, void *mem_block, size_t size)
{
	struct i2s_mt7628_data *data = dev->data;
	struct i2s_mt7628_block block = {
		.mem = mem_block,
		.size = size,
	};

	if (data->state != I2S_STATE_RUNNING && data->state != I2S_STATE_READY) {
		return -EIO;
	}

	if (size == 0U || size > data->cfg.block_size || size % I2S_FRAME_SIZE != 0U) {
		return -EINVAL;
	}

	return k_msgq_put(&data->queue, &block, SYS_TIMEOUT_MS(data->cfg.timeout));
}

static int i2s_mt7628_init(const struct device *dev)
{
	const struct i2s_mt7628_config *cfg = dev->config;
	struct i2s_mt7628_data *data = dev->data;
	int ret;

	if (!device_is_ready(cfg->clk_dev) || !device_is_ready(cfg->dma_dev)) {
		return -ENODEV;
	}

	k_msgq_init(&data->queue, data->queue_buf, sizeof(struct i2s_mt7628_block),
		    CONFIG_I2S_MT7628_TX_BLOCK_COUNT);

	sys_write32(sys_read32(cfg->clkcfg1) | SYSC_I2S, cfg->clkcfg1);

	sys_write32(sys_read32(cfg->rstctl) | SYSC_I2S, cfg->rstctl);
	k_busy_wait(I2S_RESET_USEC);
	sys_write32(sys_read32(cfg->rstctl) & ~SYSC_I2S, cfg->rstctl);

	ret = pinctrl_apply_state(cfg->pincfg, PINCTRL_STATE_DEFAULT);
	if (ret < 0) {
		return ret;
	}

	data->state = I2S_STATE_NOT_READY;

	return 0;
}

static DEVICE_API(i2s, i2s_mt7628_api) = {
	.configure = i2s_mt7628_configure,
	.config_get = i2s_mt7628_config_get,
	.read = i2s_mt7628_read,
	.write = i2s_mt7628_write,
	.trigger = i2s_mt7628_trigger,
};

#define I2S_MT7628_INIT(n)                                                                         \
	PINCTRL_DT_INST_DEFINE(n);                                                                 \
                                                                                                   \
	static const struct i2s_mt7628_config i2s_mt7628_config_##n = {                            \
		.base = DT_INST_REG_ADDR_BY_NAME(n, i2s),                                          \
		.clkcfg1 = DT_INST_REG_ADDR_BY_NAME(n, clkcfg1),                                   \
		.rstctl = DT_INST_REG_ADDR_BY_NAME(n, rstctl),                                     \
		.clk_dev = DEVICE_DT_GET(DT_INST_CLOCKS_CTLR(n)),                                  \
		.dma_dev = DEVICE_DT_GET(DT_INST_DMAS_CTLR_BY_NAME(n, tx)),                        \
		.dma_channel = DT_INST_DMAS_CELL_BY_NAME(n, tx, channel),                          \
		.dma_slot = DT_INST_DMAS_CELL_BY_NAME(n, tx, slot),                                \
		.pincfg = PINCTRL_DT_INST_DEV_CONFIG_GET(n),                                       \
	};                                                                                         \
                                                                                                   \
	static struct i2s_mt7628_data i2s_mt7628_data_##n;                                         \
                                                                                                   \
	DEVICE_DT_INST_DEFINE(n, i2s_mt7628_init, NULL, &i2s_mt7628_data_##n,                      \
			      &i2s_mt7628_config_##n, POST_KERNEL, CONFIG_I2S_INIT_PRIORITY,       \
			      &i2s_mt7628_api);

DT_INST_FOREACH_STATUS_OKAY(I2S_MT7628_INIT)
