/*
 * SPDX-FileCopyrightText: 2026 Muhammad Waleed Badar
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#define DT_DRV_COMPAT mediatek_mt7628_ephy

#include <errno.h>
#include <zephyr/device.h>
#include <zephyr/kernel.h>
#include <zephyr/drivers/mdio.h>
#include <zephyr/net/phy.h>
#include <zephyr/net/mii.h>

#include <zephyr/logging/log.h>
LOG_MODULE_REGISTER(phy_mt7628, CONFIG_PHY_LOG_LEVEL);

#include "phy_mii.h"

/*
 * Register 31 selects the bank registers 16 to 30 belong to: bit 15 chooses
 * between the banks of one port and the banks shared by all ports, bits 14
 * to 12 the bank.
 */
#define MT7628_EPHY_PAGE           31
#define MT7628_EPHY_PAGE_PORT(n)   (BIT(15) | ((n) << 12))
#define MT7628_EPHY_PAGE_SHARED(n) ((n) << 12)

/* The shared banks are reached through PHY address 0. */
#define MT7628_EPHY_GLOBAL_ADDR 0

/* How often to poll auto-negotiation status while waiting for it to complete */
#define MT7628_EPHY_AUTONEG_POLL_MS 100

struct phy_mt7628_config {
	const struct device *mdio;
	uint8_t phy_addr;
	enum phy_link_speed default_speeds;
};

struct phy_mt7628_data {
	const struct device *dev;
	phy_callback_t cb;
	void *cb_data;
	struct phy_link_state state;
	struct k_mutex mutex;
	struct k_work_delayable monitor_work;
	k_timepoint_t autoneg_timeout;
	bool autoneg_in_progress;
};

struct phy_mt7628_reg_val {
	uint8_t reg;
	uint16_t val;
};

/* Settings shared by all ports, written once through PHY address 0 */
static const struct phy_mt7628_reg_val phy_mt7628_shared_init[] = {
	{MT7628_EPHY_PAGE, MT7628_EPHY_PAGE_SHARED(2)},
	{26, 0x0000},
	{MT7628_EPHY_PAGE, MT7628_EPHY_PAGE_SHARED(4)},
	{29, 0x000d},
	{30, 0x0500},
	/* 100BASE-TX transmit waveform */
	{MT7628_EPHY_PAGE, MT7628_EPHY_PAGE_SHARED(5)},
	{19, 0x004a},
	{20, 0x015a},
	{21, 0x00ee},
	{22, 0x0033},
	{23, 0x020a},
	{24, 0x0000},
	{25, 0x024a},
	{26, 0x035a},
	{27, 0x02ee},
	{28, 0x0233},
	{29, 0x000a},
	{30, 0x0000},
};

/* Settings of one port */
static const struct phy_mt7628_reg_val phy_mt7628_port_init[] = {
	{MT7628_EPHY_PAGE, MT7628_EPHY_PAGE_PORT(0)},
	{MII_BMCR, MII_BMCR_AUTONEG_ENABLE | MII_BMCR_SPEED_100 | MII_BMCR_DUPLEX_MODE},
	/* Energy-efficient Ethernet off */
	{30, 0xa000},
	{MT7628_EPHY_PAGE, MT7628_EPHY_PAGE_PORT(2)},
	{16, 0x0606},
	{23, 0x0f0e},
	{24, 0x1610},
	{28, 0x6111},
	{30, 0x1f15},
};

static bool phy_mt7628_global_init_done;

static int phy_mt7628_read(const struct device *dev, uint16_t reg, uint32_t *val)
{
	const struct phy_mt7628_config *cfg = dev->config;
	uint16_t data;
	int ret;

	ret = mdio_read(cfg->mdio, cfg->phy_addr, (uint8_t)reg, &data);
	if (ret != 0) {
		return ret;
	}

	*val = data;

	return 0;
}

static int phy_mt7628_write(const struct device *dev, uint16_t reg, uint32_t val)
{
	const struct phy_mt7628_config *cfg = dev->config;

	return mdio_write(cfg->mdio, cfg->phy_addr, (uint8_t)reg, (uint16_t)val);
}

static int phy_mt7628_write_seq(const struct device *dev, uint8_t phy_addr,
				const struct phy_mt7628_reg_val *seq, size_t len)
{
	const struct phy_mt7628_config *cfg = dev->config;
	int ret;

	for (size_t i = 0; i < len; i++) {
		ret = mdio_write(cfg->mdio, phy_addr, seq[i].reg, seq[i].val);
		if (ret != 0) {
			return ret;
		}
	}

	return 0;
}

static int phy_mt7628_tune(const struct device *dev)
{
	const struct phy_mt7628_config *cfg = dev->config;
	int ret;

	if (!phy_mt7628_global_init_done) {
		ret = phy_mt7628_write_seq(dev, MT7628_EPHY_GLOBAL_ADDR, phy_mt7628_shared_init,
					   ARRAY_SIZE(phy_mt7628_shared_init));
		if (ret != 0) {
			return ret;
		}

		phy_mt7628_global_init_done = true;
	}

	return phy_mt7628_write_seq(dev, cfg->phy_addr, phy_mt7628_port_init,
				    ARRAY_SIZE(phy_mt7628_port_init));
}

static int phy_mt7628_check_autoneg(const struct device *dev)
{
	const struct phy_mt7628_config *cfg = dev->config;
	struct phy_mt7628_data *data = dev->data;
	uint32_t bmsr;
	uint32_t anar;
	uint32_t anlpar;
	uint32_t common;

	if (phy_mt7628_read(dev, MII_BMSR, &bmsr) != 0) {
		return -EIO;
	}

	if ((bmsr & MII_BMSR_AUTONEG_COMPLETE) == 0U) {
		if (sys_timepoint_expired(data->autoneg_timeout)) {
			LOG_DBG("PHY (%u) auto-negotiation timeout", cfg->phy_addr);
			return -ETIMEDOUT;
		}

		return -EINPROGRESS;
	}

	/* The link status bit is latched low, so read it again for the current state. */
	if ((bmsr & MII_BMSR_LINK_STATUS) == 0U) {
		if (phy_mt7628_read(dev, MII_BMSR, &bmsr) != 0) {
			return -EIO;
		}

		if ((bmsr & MII_BMSR_LINK_STATUS) == 0U) {
			return -EAGAIN;
		}
	}

	if (phy_mt7628_read(dev, MII_ANAR, &anar) != 0 ||
	    phy_mt7628_read(dev, MII_ANLPAR, &anlpar) != 0) {
		return -EIO;
	}

	common = anar & anlpar;
	if ((common & MII_ADVERTISE_100_FULL) != 0U) {
		data->state.speed = LINK_FULL_100BASE;
	} else if ((common & MII_ADVERTISE_100_HALF) != 0U) {
		data->state.speed = LINK_HALF_100BASE;
	} else if ((common & MII_ADVERTISE_10_FULL) != 0U) {
		data->state.speed = LINK_FULL_10BASE;
	} else {
		data->state.speed = LINK_HALF_10BASE;
	}

	data->state.is_up = true;

	LOG_INF("PHY (%u) link speed %s Mb, %s duplex", cfg->phy_addr,
		PHY_LINK_IS_SPEED_100M(data->state.speed) ? "100" : "10",
		PHY_LINK_IS_FULL_DUPLEX(data->state.speed) ? "full" : "half");

	return 0;
}

static int phy_mt7628_update_link(const struct device *dev)
{
	const struct phy_mt7628_config *cfg = dev->config;
	struct phy_mt7628_data *data = dev->data;
	uint32_t bmsr;
	uint32_t bmcr;

	if (phy_mt7628_read(dev, MII_BMSR, &bmsr) != 0) {
		return -EIO;
	}

	if ((bmsr & MII_BMSR_LINK_STATUS) == 0U) {
		data->state.speed = 0;
		if (data->state.is_up) {
			data->state.is_up = false;
			LOG_INF("PHY (%u) is down", cfg->phy_addr);
			return 0;
		}

		return -EAGAIN;
	}

	if (phy_mt7628_read(dev, MII_BMCR, &bmcr) != 0) {
		return -EIO;
	}

	if ((bmcr & MII_BMCR_AUTONEG_ENABLE) == 0U) {
		enum phy_link_speed speed = phy_mii_get_link_speed_bmcr_reg(dev, (uint16_t)bmcr);

		if (data->state.speed != speed || !data->state.is_up) {
			data->state.is_up = true;
			data->state.speed = speed;
			return 0;
		}

		return -EAGAIN;
	}

	if (data->state.is_up) {
		return -EAGAIN;
	}

	data->state.is_up = true;
	data->autoneg_timeout = sys_timepoint_calc(K_MSEC(CONFIG_PHY_AUTONEG_TIMEOUT_MS));

	return phy_mt7628_check_autoneg(dev);
}

static int phy_mt7628_get_link(const struct device *dev, struct phy_link_state *state)
{
	struct phy_mt7628_data *data = dev->data;

	k_mutex_lock(&data->mutex, K_FOREVER);
	*state = data->state;
	if (state->speed == 0) {
		state->is_up = false;
	}
	k_mutex_unlock(&data->mutex);

	return 0;
}

static void phy_mt7628_invoke_cb(const struct device *dev)
{
	struct phy_mt7628_data *data = dev->data;
	struct phy_link_state state;

	if (data->cb == NULL) {
		return;
	}

	(void)phy_mt7628_get_link(dev, &state);
	data->cb(dev, &state, data->cb_data);
}

static void phy_mt7628_monitor(struct k_work *work)
{
	struct k_work_delayable *dwork = k_work_delayable_from_work(work);
	struct phy_mt7628_data *data = CONTAINER_OF(dwork, struct phy_mt7628_data, monitor_work);
	const struct device *dev = data->dev;
	int ret;

	if (k_mutex_lock(&data->mutex, K_NO_WAIT) == 0) {
		if (data->autoneg_in_progress) {
			ret = phy_mt7628_check_autoneg(dev);
		} else {
			ret = phy_mt7628_update_link(dev);
		}

		data->autoneg_in_progress = (ret == -EINPROGRESS);
		if (ret == 0) {
			phy_mt7628_invoke_cb(dev);
		}

		k_mutex_unlock(&data->mutex);
	}

	k_work_reschedule(&data->monitor_work, data->autoneg_in_progress
						       ? K_MSEC(MT7628_EPHY_AUTONEG_POLL_MS)
						       : K_MSEC(CONFIG_PHY_MONITOR_PERIOD));
}

static int phy_mt7628_cfg_link(const struct device *dev, enum phy_link_speed adv_speeds,
			       enum phy_cfg_link_flag flags)
{
	const struct phy_mt7628_config *cfg = dev->config;
	struct phy_mt7628_data *data = dev->data;
	int ret;

	if (PHY_LINK_IS_SPEED_1000M(adv_speeds)) {
		LOG_ERR("PHY (%u) does not support gigabit", cfg->phy_addr);
		return -ENOTSUP;
	}

	k_mutex_lock(&data->mutex, K_FOREVER);

	if ((flags & PHY_FLAG_AUTO_NEGOTIATION_DISABLED) != 0U) {
		ret = phy_mii_set_bmcr_reg_autoneg_disabled(dev, adv_speeds);
		if (ret >= 0) {
			data->autoneg_in_progress = false;
			k_work_reschedule(&data->monitor_work, K_NO_WAIT);
		}
	} else {
		ret = phy_mii_cfg_link_autoneg(dev, adv_speeds, false);
		if (ret >= 0) {
			data->autoneg_in_progress = true;
			data->autoneg_timeout =
				sys_timepoint_calc(K_MSEC(CONFIG_PHY_AUTONEG_TIMEOUT_MS));
			k_work_reschedule(&data->monitor_work, K_MSEC(MT7628_EPHY_AUTONEG_POLL_MS));
		}
	}

	k_mutex_unlock(&data->mutex);

	return ret;
}

static int phy_mt7628_link_cb_set(const struct device *dev, phy_callback_t cb, void *user_data)
{
	struct phy_mt7628_data *data = dev->data;

	data->cb = cb;
	data->cb_data = user_data;

	phy_mt7628_invoke_cb(dev);

	return 0;
}

static int phy_mt7628_init(const struct device *dev)
{
	const struct phy_mt7628_config *cfg = dev->config;
	struct phy_mt7628_data *data = dev->data;
	int ret;

	data->dev = dev;
	k_mutex_init(&data->mutex);
	k_work_init_delayable(&data->monitor_work, phy_mt7628_monitor);

	if (!device_is_ready(cfg->mdio)) {
		LOG_ERR("PHY (%u) MDIO bus not ready", cfg->phy_addr);
		return -ENODEV;
	}

	ret = phy_mt7628_tune(dev);
	if (ret != 0) {
		LOG_ERR("PHY (%u) tuning failed: %d", cfg->phy_addr, ret);
		return ret;
	}

	ret = phy_mt7628_cfg_link(dev, cfg->default_speeds, 0);
	if (ret == -EALREADY) {
		data->autoneg_in_progress = true;
		data->autoneg_timeout = sys_timepoint_calc(K_MSEC(CONFIG_PHY_AUTONEG_TIMEOUT_MS));
	} else if (ret < 0) {
		return ret;
	}

	k_work_schedule(&data->monitor_work, K_NO_WAIT);

	return 0;
}

static DEVICE_API(ethphy, phy_mt7628_api) = {
	.get_link = phy_mt7628_get_link,
	.cfg_link = phy_mt7628_cfg_link,
	.link_cb_set = phy_mt7628_link_cb_set,
	.read = phy_mt7628_read,
	.write = phy_mt7628_write,
};

#define PHY_MT7628_INIT(n)                                                                         \
	BUILD_ASSERT(PHY_INST_GENERATE_DEFAULT_SPEEDS(n) != 0,                                     \
		     "At least one valid speed must be configured for this driver");               \
                                                                                                   \
	static const struct phy_mt7628_config phy_mt7628_config_##n = {                            \
		.mdio = DEVICE_DT_GET(DT_INST_BUS(n)),                                             \
		.phy_addr = DT_INST_REG_ADDR(n),                                                   \
		.default_speeds = PHY_INST_GENERATE_DEFAULT_SPEEDS(n),                             \
	};                                                                                         \
                                                                                                   \
	static struct phy_mt7628_data phy_mt7628_data_##n;                                         \
                                                                                                   \
	DEVICE_DT_INST_DEFINE(n, phy_mt7628_init, NULL, &phy_mt7628_data_##n,                      \
			      &phy_mt7628_config_##n, POST_KERNEL, CONFIG_PHY_INIT_PRIORITY,       \
			      &phy_mt7628_api);

DT_INST_FOREACH_STATUS_OKAY(PHY_MT7628_INIT)
