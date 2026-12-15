/*
 * SPDX-FileCopyrightText: 2026 Muhammad Waleed Badar
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#define DT_DRV_COMPAT mediatek_mt7628_spi

#include <errno.h>

#include <zephyr/device.h>
#include <zephyr/drivers/clock_control.h>
#include <zephyr/drivers/pinctrl.h>
#include <zephyr/drivers/spi.h>
#include <zephyr/irq.h>
#include <zephyr/irq_nextlevel.h>
#include <zephyr/kernel.h>
#include <zephyr/sys/sys_io.h>
#include <zephyr/sys/util.h>

#include <zephyr/logging/log.h>
LOG_MODULE_REGISTER(spi_mt7628, CONFIG_SPI_LOG_LEVEL);

#include "spi_context.h"

#define SPI_TRANS       0x00
#define SPI_TRANS_START BIT(8)
#define SPI_TRANS_BUSY  BIT(16)

/* The command register is followed by eight data registers */
#define SPI_OPCODE 0x04
#define SPI_DATA0  0x08

#define SPI_MASTER              0x28
#define SPI_MASTER_MORE_BUFMODE BIT(2)
#define SPI_MASTER_CPOL         BIT(4)
#define SPI_MASTER_CPHA         BIT(5)
#define SPI_MASTER_INT_EN       BIT(9)
#define SPI_MASTER_FULL_DUPLEX  BIT(10)
#define SPI_MASTER_CLK_SEL      GENMASK(27, 16)
#define SPI_MASTER_SLAVE_SEL    GENMASK(31, 29)

/* Lengths in bits */
#define SPI_MOREBUF         0x2c
#define SPI_MOREBUF_TX_LEN  GENMASK(8, 0)
#define SPI_MOREBUF_RX_LEN  GENMASK(20, 12)
#define SPI_MOREBUF_CMD_LEN GENMASK(29, 24)

/* Reading it acknowledges the interrupt */
#define SPI_STATUS      0x34
#define SPI_STATUS_DONE BIT(0)

/* Chip selects driven active */
#define SPI_POLAR 0x38

#define SPI_CMD_MAX_BYTES  4U
#define SPI_DATA_MAX_BYTES 32U

#define SPI_CLK_DIV_MIN 2U
#define SPI_CLK_DIV_MAX 4097U

#define SPI_NUM_CS 2U

#define SPI_BUSY_TIMEOUT_US 100000U

struct spi_mt7628_config {
	mem_addr_t base;
	const struct device *clk_dev;
	const struct pinctrl_dev_config *pincfg;
#ifdef CONFIG_SPI_MT7628_INTERRUPT
	const struct device *intc;
	uint32_t irq;
	void (*irq_connect)(void);
#endif
};

struct spi_mt7628_data {
	struct spi_context ctx;
	/* Bytes of the chunk on the wire */
	size_t chunk_len;
};

static int spi_mt7628_wait(const struct device *dev)
{
	const struct spi_mt7628_config *cfg = dev->config;

	if (!WAIT_FOR((sys_read32(cfg->base + SPI_TRANS) & SPI_TRANS_BUSY) == 0U,
		      SPI_BUSY_TIMEOUT_US, k_busy_wait(1))) {
		LOG_ERR("Controller stays busy");
		return -ETIMEDOUT;
	}

	return 0;
}

static void spi_mt7628_start(const struct device *dev)
{
	const struct spi_mt7628_config *cfg = dev->config;

	sys_write32(sys_read32(cfg->base + SPI_TRANS) | SPI_TRANS_START, cfg->base + SPI_TRANS);
}

static int spi_mt7628_configure(const struct device *dev, const struct spi_config *spi_cfg)
{
	const struct spi_mt7628_config *cfg = dev->config;
	struct spi_mt7628_data *data = dev->data;
	uint32_t master;
	uint32_t rate;
	uint32_t div;
	int ret;

	if (spi_context_configured(&data->ctx, spi_cfg)) {
		return 0;
	}

	if (SPI_OP_MODE_GET(spi_cfg->operation) != SPI_OP_MODE_CONTROLLER ||
	    SPI_WORD_SIZE_GET(spi_cfg->operation) != 8U) {
		return -ENOTSUP;
	}

	if ((spi_cfg->operation &
	     (SPI_TRANSFER_LSB | SPI_HALF_DUPLEX | SPI_MODE_LOOP | SPI_CS_ACTIVE_HIGH)) != 0U) {
		return -ENOTSUP;
	}

	if (spi_cfg->peripheral >= SPI_NUM_CS || spi_cfg->frequency == 0U) {
		return -EINVAL;
	}

	ret = clock_control_get_rate(cfg->clk_dev, NULL, &rate);
	if (ret != 0) {
		return ret;
	}

	div = DIV_ROUND_UP(rate, spi_cfg->frequency);
	if (div > SPI_CLK_DIV_MAX) {
		return -EINVAL;
	}

	div = MAX(div, SPI_CLK_DIV_MIN);

	master = sys_read32(cfg->base + SPI_MASTER);
	master &= ~(SPI_MASTER_CLK_SEL | SPI_MASTER_CPOL | SPI_MASTER_CPHA |
		    SPI_MASTER_FULL_DUPLEX | SPI_MASTER_INT_EN);
	master |= SPI_MASTER_SLAVE_SEL | SPI_MASTER_MORE_BUFMODE;
	master |= FIELD_PREP(SPI_MASTER_CLK_SEL, div - SPI_CLK_DIV_MIN);

	if ((spi_cfg->operation & SPI_MODE_CPOL) != 0U) {
		master |= SPI_MASTER_CPOL;
	}

	if ((spi_cfg->operation & SPI_MODE_CPHA) != 0U) {
		master |= SPI_MASTER_CPHA;
	}

	sys_write32(master, cfg->base + SPI_MASTER);

	data->ctx.config = spi_cfg;

	return 0;
}

/* The first bytes go out of the command register, most significant byte first */
static void spi_mt7628_write(const struct device *dev, const uint8_t *buf, size_t len)
{
	const struct spi_mt7628_config *cfg = dev->config;
	size_t cmd_len = MIN(len, SPI_CMD_MAX_BYTES);
	uint32_t regs[1U + (SPI_DATA_MAX_BYTES / sizeof(uint32_t))] = {0};

	for (size_t i = 0; i < cmd_len; i++) {
		regs[0] = (regs[0] << 8) | buf[i];
	}

	for (size_t i = cmd_len; i < len; i++) {
		size_t pos = i - cmd_len;

		regs[1U + (pos / sizeof(uint32_t))] |= (uint32_t)buf[i]
						       << (8U * (pos % sizeof(uint32_t)));
	}

	for (size_t i = 0; i < ARRAY_SIZE(regs); i++) {
		sys_write32(regs[i], cfg->base + SPI_OPCODE + (i * sizeof(uint32_t)));
	}

	sys_write32(FIELD_PREP(SPI_MOREBUF_CMD_LEN, cmd_len * 8U) |
			    FIELD_PREP(SPI_MOREBUF_TX_LEN, (len - cmd_len) * 8U),
		    cfg->base + SPI_MOREBUF);
}

static void spi_mt7628_read(const struct device *dev, uint8_t *buf, size_t len)
{
	const struct spi_mt7628_config *cfg = dev->config;
	uint32_t val = 0;

	for (size_t i = 0; i < len; i++) {
		if ((i % sizeof(uint32_t)) == 0U) {
			val = sys_read32(cfg->base + SPI_DATA0 + i);
		}

		buf[i] = (uint8_t)(val >> (8U * (i % sizeof(uint32_t))));
	}
}

/*
 * Start the next chunk of the transfer. The controller shifts data in one
 * direction at a time, so a chunk either sends from a transmit buffer or
 * fills a receive buffer.
 */
static int spi_mt7628_chunk_start(const struct device *dev)
{
	const struct spi_mt7628_config *cfg = dev->config;
	struct spi_mt7628_data *data = dev->data;
	struct spi_context *ctx = &data->ctx;
	size_t len = spi_context_max_continuous_chunk(ctx);

	if (spi_context_tx_buf_on(ctx)) {
		if (spi_context_rx_buf_on(ctx)) {
			return -ENOTSUP;
		}

		len = MIN(len, SPI_CMD_MAX_BYTES + SPI_DATA_MAX_BYTES);
		spi_mt7628_write(dev, ctx->tx_buf, len);
	} else {
		len = MIN(len, SPI_DATA_MAX_BYTES);
		sys_write32(FIELD_PREP(SPI_MOREBUF_RX_LEN, len * 8U), cfg->base + SPI_MOREBUF);
	}

	data->chunk_len = len;
	spi_mt7628_start(dev);

	return 0;
}

/* Collect what the finished chunk received and move on in the buffers */
static void spi_mt7628_chunk_end(const struct device *dev)
{
	struct spi_mt7628_data *data = dev->data;
	struct spi_context *ctx = &data->ctx;

	if (!spi_context_tx_buf_on(ctx) && spi_context_rx_buf_on(ctx)) {
		spi_mt7628_read(dev, ctx->rx_buf, data->chunk_len);
	}

	spi_context_update_tx(ctx, 1, data->chunk_len);
	spi_context_update_rx(ctx, 1, data->chunk_len);
}

static bool spi_mt7628_xfer_ongoing(const struct device *dev)
{
	struct spi_mt7628_data *data = dev->data;

	return spi_context_tx_on(&data->ctx) || spi_context_rx_on(&data->ctx);
}

static void spi_mt7628_xfer_end(const struct device *dev, int status)
{
	const struct spi_mt7628_config *cfg = dev->config;
	struct spi_mt7628_data *data = dev->data;

	if (status != 0 || (data->ctx.config->operation & SPI_HOLD_ON_CS) == 0U) {
		sys_write32(0, cfg->base + SPI_POLAR);
	}
}

#ifdef CONFIG_SPI_MT7628_INTERRUPT

static void spi_mt7628_int_enable(const struct device *dev, bool enable)
{
	const struct spi_mt7628_config *cfg = dev->config;
	uint32_t master = sys_read32(cfg->base + SPI_MASTER);

	WRITE_BIT(master, LOG2(SPI_MASTER_INT_EN), enable);
	sys_write32(master, cfg->base + SPI_MASTER);
}

/* A chunk is done: start the next one or finish the transfer */
static void spi_mt7628_isr(const struct device *dev)
{
	const struct spi_mt7628_config *cfg = dev->config;
	struct spi_mt7628_data *data = dev->data;
	int ret = 0;

	if ((sys_read32(cfg->base + SPI_STATUS) & SPI_STATUS_DONE) == 0U) {
		return;
	}

	spi_mt7628_chunk_end(dev);

	if (spi_mt7628_xfer_ongoing(dev)) {
		ret = spi_mt7628_chunk_start(dev);
		if (ret == 0) {
			return;
		}
	}

	spi_mt7628_int_enable(dev, false);
	spi_mt7628_xfer_end(dev, ret);
	spi_context_complete(&data->ctx, dev, ret);
}

static int spi_mt7628_xfer(const struct device *dev)
{
	const struct spi_mt7628_config *cfg = dev->config;
	struct spi_mt7628_data *data = dev->data;
	int ret;

	if (!spi_mt7628_xfer_ongoing(dev)) {
		spi_mt7628_xfer_end(dev, 0);
		spi_context_complete(&data->ctx, dev, 0);
		return spi_context_wait_for_completion(&data->ctx);
	}

	/* Drop a stale completion before the interrupt is let through */
	(void)sys_read32(cfg->base + SPI_STATUS);
	spi_mt7628_int_enable(dev, true);

	ret = spi_mt7628_chunk_start(dev);
	if (ret == 0) {
		ret = spi_context_wait_for_completion(&data->ctx);
	}

	if (ret != 0) {
		spi_mt7628_int_enable(dev, false);
		spi_mt7628_xfer_end(dev, ret);
	}

	return ret;
}

#else /* CONFIG_SPI_MT7628_INTERRUPT */

static int spi_mt7628_xfer(const struct device *dev)
{
	int ret = 0;

	while (ret == 0 && spi_mt7628_xfer_ongoing(dev)) {
		ret = spi_mt7628_chunk_start(dev);
		if (ret == 0) {
			ret = spi_mt7628_wait(dev);
		}

		if (ret == 0) {
			spi_mt7628_chunk_end(dev);
		}
	}

	spi_mt7628_xfer_end(dev, ret);

	return ret;
}

#endif /* CONFIG_SPI_MT7628_INTERRUPT */

static int spi_mt7628_transceive_start(const struct device *dev, const struct spi_config *spi_cfg,
				       const struct spi_buf_set *tx_bufs,
				       const struct spi_buf_set *rx_bufs, bool asynchronous,
				       spi_callback_t cb, void *userdata)
{
	const struct spi_mt7628_config *cfg = dev->config;
	struct spi_mt7628_data *data = dev->data;
	int ret;

	spi_context_lock(&data->ctx, asynchronous, cb, userdata, spi_cfg);

	ret = spi_mt7628_configure(dev, spi_cfg);
	if (ret != 0) {
		goto out;
	}

	ret = spi_mt7628_wait(dev);
	if (ret != 0) {
		goto out;
	}

	spi_context_buffers_setup(&data->ctx, tx_bufs, rx_bufs, 1);

	sys_write32(BIT(spi_cfg->peripheral), cfg->base + SPI_POLAR);

	ret = spi_mt7628_xfer(dev);

out:
	spi_context_release(&data->ctx, ret);

	return ret;
}

static int spi_mt7628_transceive(const struct device *dev, const struct spi_config *spi_cfg,
				 const struct spi_buf_set *tx_bufs,
				 const struct spi_buf_set *rx_bufs)
{
	return spi_mt7628_transceive_start(dev, spi_cfg, tx_bufs, rx_bufs, false, NULL, NULL);
}

#ifdef CONFIG_SPI_ASYNC
static int spi_mt7628_transceive_async(const struct device *dev, const struct spi_config *spi_cfg,
				       const struct spi_buf_set *tx_bufs,
				       const struct spi_buf_set *rx_bufs, spi_callback_t cb,
				       void *userdata)
{
	if (!IS_ENABLED(CONFIG_SPI_MT7628_INTERRUPT)) {
		return -ENOTSUP;
	}

	return spi_mt7628_transceive_start(dev, spi_cfg, tx_bufs, rx_bufs, true, cb, userdata);
}
#endif

static int spi_mt7628_release(const struct device *dev, const struct spi_config *spi_cfg)
{
	const struct spi_mt7628_config *cfg = dev->config;
	struct spi_mt7628_data *data = dev->data;

	ARG_UNUSED(spi_cfg);

	sys_write32(0, cfg->base + SPI_POLAR);
	spi_context_unlock_unconditionally(&data->ctx);

	return 0;
}

static int spi_mt7628_init(const struct device *dev)
{
	const struct spi_mt7628_config *cfg = dev->config;
	struct spi_mt7628_data *data = dev->data;
	int ret;

	if (!device_is_ready(cfg->clk_dev)) {
		return -ENODEV;
	}

	ret = clock_control_on(cfg->clk_dev, NULL);
	if (ret != 0) {
		return ret;
	}

	ret = pinctrl_apply_state(cfg->pincfg, PINCTRL_STATE_DEFAULT);
	if (ret < 0 && ret != -ENOENT) {
		return ret;
	}

	sys_write32(0, cfg->base + SPI_POLAR);
	spi_context_unlock_unconditionally(&data->ctx);

#ifdef CONFIG_SPI_MT7628_INTERRUPT
	if (!device_is_ready(cfg->intc)) {
		return -ENODEV;
	}

	spi_mt7628_int_enable(dev, false);
	cfg->irq_connect();
	irq_enable_next_level(cfg->intc, cfg->irq);
#endif

	return 0;
}

static DEVICE_API(spi, spi_mt7628_api) = {
	.transceive = spi_mt7628_transceive,
#ifdef CONFIG_SPI_ASYNC
	.transceive_async = spi_mt7628_transceive_async,
#endif
	.release = spi_mt7628_release,
};

#ifdef CONFIG_SPI_MT7628_INTERRUPT
#define SPI_MT7628_IRQ_DEFINE(n)                                                                   \
	static void spi_mt7628_irq_connect_##n(void)                                               \
	{                                                                                          \
		IRQ_CONNECT(DT_INST_IRQN(n), 0, spi_mt7628_isr, DEVICE_DT_INST_GET(n), 0);         \
	}
#define SPI_MT7628_IRQ_CONFIG(n)                                                                   \
	.intc = DEVICE_DT_GET(DT_INST_IRQ_INTC(n)), .irq = DT_INST_IRQ(n, irq),                    \
	.irq_connect = spi_mt7628_irq_connect_##n,
#else
#define SPI_MT7628_IRQ_DEFINE(n)
#define SPI_MT7628_IRQ_CONFIG(n)
#endif

#define SPI_MT7628_INIT(n)                                                                         \
	PINCTRL_DT_INST_DEFINE(n);                                                                 \
	SPI_MT7628_IRQ_DEFINE(n)                                                                   \
                                                                                                   \
	static const struct spi_mt7628_config spi_mt7628_config_##n = {                            \
		.base = DT_INST_REG_ADDR(n),                                                       \
		.clk_dev = DEVICE_DT_GET(DT_INST_CLOCKS_CTLR(n)),                                  \
		.pincfg = PINCTRL_DT_INST_DEV_CONFIG_GET(n),                                       \
		SPI_MT7628_IRQ_CONFIG(n)};                                                         \
                                                                                                   \
	static struct spi_mt7628_data spi_mt7628_data_##n = {                                      \
		SPI_CONTEXT_INIT_LOCK(spi_mt7628_data_##n, ctx),                                   \
		SPI_CONTEXT_INIT_SYNC(spi_mt7628_data_##n, ctx),                                   \
	};                                                                                         \
                                                                                                   \
	SPI_DEVICE_DT_INST_DEFINE(n, spi_mt7628_init, NULL, &spi_mt7628_data_##n,                  \
				  &spi_mt7628_config_##n, POST_KERNEL, CONFIG_SPI_INIT_PRIORITY,   \
				  &spi_mt7628_api);

DT_INST_FOREACH_STATUS_OKAY(SPI_MT7628_INIT)
