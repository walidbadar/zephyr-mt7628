/*
 * SPDX-FileCopyrightText: 2026 Muhammad Waleed Badar
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#define DT_DRV_COMPAT mediatek_mt7628_mdio

#include <zephyr/kernel.h>
#include <zephyr/drivers/mdio.h>
#include <zephyr/sys/util.h>

#include <zephyr/logging/log.h>
LOG_MODULE_REGISTER(mdio_mt7628, CONFIG_MDIO_LOG_LEVEL);

/* PHY Control Register 0: command, PHY address, register address and write data */
#define MT7628_PCR0            0x0
#define MT7628_PCR0_PHY_ADDR   GENMASK(4, 0)
#define MT7628_PCR0_PHY_REG    GENMASK(12, 8)
#define MT7628_PCR0_WT_PHY_CMD BIT(13)
#define MT7628_PCR0_RD_PHY_CMD BIT(14)
#define MT7628_PCR0_WT_DATA    GENMASK(31, 16)

/* PHY Control Register 1: completion flags and read data */
#define MT7628_PCR1         0x4
#define MT7628_PCR1_WT_DONE BIT(0)
#define MT7628_PCR1_RD_RDY  BIT(1)
#define MT7628_PCR1_RD_DATA GENMASK(31, 16)

#define MT7628_MDIO_TIMEOUT_US 10000

struct mdio_mt7628_config {
	mem_addr_t base;
};

struct mdio_mt7628_data {
	struct k_mutex lock;
};

static bool mdio_mt7628_wait(const struct device *dev, uint32_t flag, bool set)
{
	const struct mdio_mt7628_config *cfg = dev->config;

	return WAIT_FOR(((sys_read32(cfg->base + MT7628_PCR1) & flag) != 0U) == set,
			MT7628_MDIO_TIMEOUT_US, k_busy_wait(1));
}

static int mdio_mt7628_read(const struct device *dev, uint8_t prtad, uint8_t regad, uint16_t *data)
{
	const struct mdio_mt7628_config *cfg = dev->config;
	struct mdio_mt7628_data *dev_data = dev->data;
	int ret = 0;

	if (prtad > 31U || regad > 31U) {
		return -EINVAL;
	}

	k_mutex_lock(&dev_data->lock, K_FOREVER);

	if (!mdio_mt7628_wait(dev, MT7628_PCR1_RD_RDY, false)) {
		ret = -ETIMEDOUT;
		goto out;
	}

	sys_write32(MT7628_PCR0_RD_PHY_CMD | FIELD_PREP(MT7628_PCR0_PHY_REG, regad) |
			    FIELD_PREP(MT7628_PCR0_PHY_ADDR, prtad),
		    cfg->base + MT7628_PCR0);

	if (!mdio_mt7628_wait(dev, MT7628_PCR1_RD_RDY, true)) {
		ret = -ETIMEDOUT;
		goto out;
	}

	*data = FIELD_GET(MT7628_PCR1_RD_DATA, sys_read32(cfg->base + MT7628_PCR1));

out:
	k_mutex_unlock(&dev_data->lock);

	if (ret != 0) {
		LOG_ERR("Read of PHY %u register %u timed out", prtad, regad);
	}

	return ret;
}

static int mdio_mt7628_write(const struct device *dev, uint8_t prtad, uint8_t regad, uint16_t data)
{
	const struct mdio_mt7628_config *cfg = dev->config;
	struct mdio_mt7628_data *dev_data = dev->data;
	int ret = 0;

	if (prtad > 31U || regad > 31U) {
		return -EINVAL;
	}

	k_mutex_lock(&dev_data->lock, K_FOREVER);

	if (!mdio_mt7628_wait(dev, MT7628_PCR1_WT_DONE, false)) {
		ret = -ETIMEDOUT;
		goto out;
	}

	sys_write32(MT7628_PCR0_WT_PHY_CMD | FIELD_PREP(MT7628_PCR0_WT_DATA, data) |
			    FIELD_PREP(MT7628_PCR0_PHY_REG, regad) |
			    FIELD_PREP(MT7628_PCR0_PHY_ADDR, prtad),
		    cfg->base + MT7628_PCR0);

	if (!mdio_mt7628_wait(dev, MT7628_PCR1_WT_DONE, true)) {
		ret = -ETIMEDOUT;
	}

out:
	k_mutex_unlock(&dev_data->lock);

	if (ret != 0) {
		LOG_ERR("Write of PHY %u register %u timed out", prtad, regad);
	}

	return ret;
}

static int mdio_mt7628_init(const struct device *dev)
{
	struct mdio_mt7628_data *dev_data = dev->data;

	k_mutex_init(&dev_data->lock);

	return 0;
}

static DEVICE_API(mdio, mdio_mt7628_api) = {
	.read = mdio_mt7628_read,
	.write = mdio_mt7628_write,
};

#define MDIO_MT7628_INIT(n)                                                                        \
	static struct mdio_mt7628_data mdio_mt7628_data_##n;                                       \
                                                                                                   \
	static const struct mdio_mt7628_config mdio_mt7628_config_##n = {                          \
		.base = DT_INST_REG_ADDR(n),                                                       \
	};                                                                                         \
                                                                                                   \
	DEVICE_DT_INST_DEFINE(n, mdio_mt7628_init, NULL, &mdio_mt7628_data_##n,                    \
			      &mdio_mt7628_config_##n, POST_KERNEL, CONFIG_MDIO_INIT_PRIORITY,     \
			      &mdio_mt7628_api);

DT_INST_FOREACH_STATUS_OKAY(MDIO_MT7628_INIT)
