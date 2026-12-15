/*
 * SPDX-FileCopyrightText: 2026 Muhammad Waleed Badar
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#define DT_DRV_COMPAT mediatek_mt7628_pinctrl

#include <zephyr/arch/cpu.h>
#include <zephyr/devicetree.h>
#include <zephyr/drivers/pinctrl.h>
#include <zephyr/dt-bindings/pinctrl/mt7628-pinctrl.h>
#include <zephyr/sys/util.h>

#define MT7628_MODE_BASE DT_INST_REG_ADDR_BY_NAME(0, mode)
#define MT7628_AGPIO_CFG DT_INST_REG_ADDR_BY_NAME(0, agpio)

/* EPHY P1 to P4 pads in digital mode; any set bit switches all four ports. */
#define MT7628_AGPIO_CFG_EPHY_GPIO_AIO_EN GENMASK(20, 17)
/* EPHY P0 disabled */
#define MT7628_AGPIO_CFG_EPHY_P0_DIS      BIT(16)
/* I2S SDI, SDO, WS and CLK pads in digital mode */
#define MT7628_AGPIO_CFG_I2S_AIO_EN       GENMASK(3, 0)

#define MT7628_PINMUX_FIELD(mux, name)                                                             \
	(((mux) >> MT7628_PINMUX_##name##_POS) & MT7628_PINMUX_##name##_MASK)

#define MT7628_PINMUX_VAL(mux)   MT7628_PINMUX_FIELD(mux, VAL)
#define MT7628_PINMUX_FMSK(mux)  MT7628_PINMUX_FIELD(mux, FMSK)
#define MT7628_PINMUX_SHIFT(mux) MT7628_PINMUX_FIELD(mux, SHIFT)
#define MT7628_PINMUX_REG(mux)   MT7628_PINMUX_FIELD(mux, REG)
#define MT7628_PINMUX_AGPIO(mux) MT7628_PINMUX_FIELD(mux, AGPIO)

static void mt7628_pinctrl_set_mode(pinctrl_soc_pin_t mux)
{
	mem_addr_t reg = MT7628_MODE_BASE + (MT7628_PINMUX_REG(mux) * sizeof(uint32_t));
	uint32_t shift = MT7628_PINMUX_SHIFT(mux);
	uint32_t val;

	val = sys_read32(reg);
	val &= ~(MT7628_PINMUX_FMSK(mux) << shift);
	val |= MT7628_PINMUX_VAL(mux) << shift;
	sys_write32(val, reg);
}

static int mt7628_pinctrl_set_agpio(pinctrl_soc_pin_t mux)
{
	uint32_t val = sys_read32(MT7628_AGPIO_CFG);

	switch (MT7628_PINMUX_AGPIO(mux)) {
	case MT7628_AGPIO_NONE:
		return 0;
	case MT7628_AGPIO_EPHY_P1_P4_DIGITAL:
		val |= MT7628_AGPIO_CFG_EPHY_GPIO_AIO_EN;
		break;
	case MT7628_AGPIO_EPHY_P1_P4_ANALOG:
		val &= ~MT7628_AGPIO_CFG_EPHY_GPIO_AIO_EN;
		break;
	case MT7628_AGPIO_EPHY_P0_ENABLE:
		val &= ~MT7628_AGPIO_CFG_EPHY_P0_DIS;
		break;
	case MT7628_AGPIO_EPHY_P0_DISABLE:
		val |= MT7628_AGPIO_CFG_EPHY_P0_DIS;
		break;
	case MT7628_AGPIO_I2S_DIGITAL:
		val |= MT7628_AGPIO_CFG_I2S_AIO_EN;
		break;
	default:
		return -EINVAL;
	}

	sys_write32(val, MT7628_AGPIO_CFG);

	return 0;
}

int pinctrl_configure_pins(const pinctrl_soc_pin_t *pins, uint8_t pin_cnt, uintptr_t reg)
{
	int ret;

	ARG_UNUSED(reg);

	for (uint8_t i = 0U; i < pin_cnt; i++) {
		if (MT7628_PINMUX_FMSK(pins[i]) != 0U) {
			mt7628_pinctrl_set_mode(pins[i]);
		}

		ret = mt7628_pinctrl_set_agpio(pins[i]);
		if (ret != 0) {
			return ret;
		}
	}

	return 0;
}
