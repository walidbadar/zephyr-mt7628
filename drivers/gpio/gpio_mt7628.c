/*
 * SPDX-FileCopyrightText: 2026 Muhammad Waleed Badar
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#define DT_DRV_COMPAT mediatek_mt7628_gpio

#include <errno.h>

#include <zephyr/device.h>
#include <zephyr/drivers/gpio.h>
#include <zephyr/drivers/gpio/gpio_utils.h>
#include <zephyr/irq.h>
#include <zephyr/sys/sys_io.h>

/* One register per bank of 32 pins */
#define GPIO_CTRL 0x00
#define GPIO_POL  0x10
#define GPIO_DATA 0x20
#define GPIO_DSET 0x30
#define GPIO_DCLR 0x40

struct gpio_mt7628_config {
	struct gpio_driver_config common;
	mem_addr_t base;
	uint8_t bank;
};

struct gpio_mt7628_data {
	struct gpio_driver_data common;
};

static inline mem_addr_t gpio_mt7628_reg(const struct device *dev, uint32_t reg)
{
	const struct gpio_mt7628_config *cfg = dev->config;

	return cfg->base + reg + (cfg->bank * sizeof(uint32_t));
}

static int gpio_mt7628_pin_configure(const struct device *dev, gpio_pin_t pin, gpio_flags_t flags)
{
	mem_addr_t ctrl = gpio_mt7628_reg(dev, GPIO_CTRL);
	unsigned int key;

	if ((flags & (GPIO_SINGLE_ENDED | GPIO_PULL_UP | GPIO_PULL_DOWN)) != 0U) {
		return -ENOTSUP;
	}

	switch (flags & GPIO_DIR_MASK) {
	case GPIO_INPUT:
		key = irq_lock();
		sys_write32(sys_read32(ctrl) & ~BIT(pin), ctrl);
		irq_unlock(key);
		break;
	case GPIO_OUTPUT:
		if ((flags & GPIO_OUTPUT_INIT_HIGH) != 0U) {
			sys_write32(BIT(pin), gpio_mt7628_reg(dev, GPIO_DSET));
		} else if ((flags & GPIO_OUTPUT_INIT_LOW) != 0U) {
			sys_write32(BIT(pin), gpio_mt7628_reg(dev, GPIO_DCLR));
		}

		key = irq_lock();
		sys_write32(sys_read32(ctrl) | BIT(pin), ctrl);
		irq_unlock(key);
		break;
	default:
		return -ENOTSUP;
	}

	return 0;
}

static int gpio_mt7628_port_get_raw(const struct device *dev, gpio_port_value_t *value)
{
	*value = sys_read32(gpio_mt7628_reg(dev, GPIO_DATA));

	return 0;
}

static int gpio_mt7628_port_set_bits_raw(const struct device *dev, gpio_port_pins_t pins)
{
	sys_write32(pins, gpio_mt7628_reg(dev, GPIO_DSET));

	return 0;
}

static int gpio_mt7628_port_clear_bits_raw(const struct device *dev, gpio_port_pins_t pins)
{
	sys_write32(pins, gpio_mt7628_reg(dev, GPIO_DCLR));

	return 0;
}

static int gpio_mt7628_port_set_masked_raw(const struct device *dev, gpio_port_pins_t mask,
					   gpio_port_value_t value)
{
	sys_write32(value & mask, gpio_mt7628_reg(dev, GPIO_DSET));
	sys_write32(~value & mask, gpio_mt7628_reg(dev, GPIO_DCLR));

	return 0;
}

static int gpio_mt7628_port_toggle_bits(const struct device *dev, gpio_port_pins_t pins)
{
	unsigned int key = irq_lock();
	uint32_t value = sys_read32(gpio_mt7628_reg(dev, GPIO_DATA));

	sys_write32(~value & pins, gpio_mt7628_reg(dev, GPIO_DSET));
	sys_write32(value & pins, gpio_mt7628_reg(dev, GPIO_DCLR));
	irq_unlock(key);

	return 0;
}

/* The pin interrupts go through the system interrupt controller, which has no driver */
static int gpio_mt7628_pin_interrupt_configure(const struct device *dev, gpio_pin_t pin,
					       enum gpio_int_mode mode, enum gpio_int_trig trig)
{
	ARG_UNUSED(dev);
	ARG_UNUSED(pin);
	ARG_UNUSED(trig);

	return (mode == GPIO_INT_MODE_DISABLED) ? 0 : -ENOTSUP;
}

static int gpio_mt7628_init(const struct device *dev)
{
	const struct gpio_mt7628_config *cfg = dev->config;
	mem_addr_t pol = gpio_mt7628_reg(dev, GPIO_POL);

	/* The data registers report the pin levels without inversion */
	sys_write32(sys_read32(pol) & ~cfg->common.port_pin_mask, pol);

	return 0;
}

static DEVICE_API(gpio, gpio_mt7628_api) = {
	.pin_configure = gpio_mt7628_pin_configure,
	.port_get_raw = gpio_mt7628_port_get_raw,
	.port_set_masked_raw = gpio_mt7628_port_set_masked_raw,
	.port_set_bits_raw = gpio_mt7628_port_set_bits_raw,
	.port_clear_bits_raw = gpio_mt7628_port_clear_bits_raw,
	.port_toggle_bits = gpio_mt7628_port_toggle_bits,
	.pin_interrupt_configure = gpio_mt7628_pin_interrupt_configure,
};

#define GPIO_MT7628_INIT(n)                                                                        \
	static const struct gpio_mt7628_config gpio_mt7628_config_##n = {                          \
		.common = {.port_pin_mask = GPIO_PORT_PIN_MASK_FROM_DT_INST(n)},                   \
		.base = DT_REG_ADDR(DT_INST_PARENT(n)),                                            \
		.bank = DT_INST_REG_ADDR(n),                                                       \
	};                                                                                         \
                                                                                                   \
	static struct gpio_mt7628_data gpio_mt7628_data_##n;                                       \
                                                                                                   \
	DEVICE_DT_INST_DEFINE(n, gpio_mt7628_init, NULL, &gpio_mt7628_data_##n,                    \
			      &gpio_mt7628_config_##n, PRE_KERNEL_1, CONFIG_GPIO_INIT_PRIORITY,    \
			      &gpio_mt7628_api);

DT_INST_FOREACH_STATUS_OKAY(GPIO_MT7628_INIT)
