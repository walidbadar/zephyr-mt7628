/*
 * SPDX-FileCopyrightText: 2026 Muhammad Waleed Badar
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef ZEPHYR_INCLUDE_DT_BINDINGS_PINCTRL_MT7628_PINCTRL_H_
#define ZEPHYR_INCLUDE_DT_BINDINGS_PINCTRL_MT7628_PINCTRL_H_

/**
 * @file
 * @brief Pin multiplexing entries for the MediaTek MT7628.
 *
 * The MT7628 multiplexes its pins in groups. Each group is a 1 or 2 bit
 * field of the GPIO1_MODE or GPIO2_MODE register that selects the function
 * of every pin of the group at once. A pinmux entry encodes the register,
 * the position and mask of the field and the value to write. A field mask
 * of 0 means that the entry has no mode register field.
 *
 * The EPHY pads are switched between their analog Ethernet function and the
 * digital functions by the AGPIO_CFG register; an entry carries the AGPIO
 * operation to apply, if any. The SD, UART2, PWM0, PWM1 and SPIS groups live
 * on the EPHY P1 to P4 pads and switch them to digital.
 */

/* --- Entry encoding --- */
/** @brief Position of the value written to the mode field. */
#define MT7628_PINMUX_VAL_POS    0
/** @brief Mask of the value written to the mode field. */
#define MT7628_PINMUX_VAL_MASK   0x3
/** @brief Position of the mode field mask. */
#define MT7628_PINMUX_FMSK_POS   2
/** @brief Mask of the mode field mask. */
#define MT7628_PINMUX_FMSK_MASK  0x3
/** @brief Position of the mode field bit position. */
#define MT7628_PINMUX_SHIFT_POS  4
/** @brief Mask of the mode field bit position. */
#define MT7628_PINMUX_SHIFT_MASK 0x1f
/** @brief Position of the mode register index. */
#define MT7628_PINMUX_REG_POS    9
/** @brief Mask of the mode register index. */
#define MT7628_PINMUX_REG_MASK   0x1
/** @brief Position of the AGPIO operation. */
#define MT7628_PINMUX_AGPIO_POS  10
/** @brief Mask of the AGPIO operation. */
#define MT7628_PINMUX_AGPIO_MASK 0x7

/** @brief Mode register index of GPIO1_MODE. */
#define MT7628_GPIO1_MODE 0
/** @brief Mode register index of GPIO2_MODE. */
#define MT7628_GPIO2_MODE 1

/** @brief AGPIO operation: leave AGPIO_CFG unchanged. */
#define MT7628_AGPIO_NONE               0
/** @brief AGPIO operation: switch the EPHY P1 to P4 pads to digital. */
#define MT7628_AGPIO_EPHY_P1_P4_DIGITAL 1
/** @brief AGPIO operation: switch the EPHY P1 to P4 pads to analog. */
#define MT7628_AGPIO_EPHY_P1_P4_ANALOG  2
/** @brief AGPIO operation: enable EPHY P0. */
#define MT7628_AGPIO_EPHY_P0_ENABLE     3
/** @brief AGPIO operation: disable EPHY P0. */
#define MT7628_AGPIO_EPHY_P0_DISABLE    4
/** @brief AGPIO operation: switch the I2S pads to digital. */
#define MT7628_AGPIO_I2S_DIGITAL         5

/**
 * @brief Encode a pinmux entry.
 *
 * @param reg Mode register index, MT7628_GPIO1_MODE or MT7628_GPIO2_MODE.
 * @param shift Bit position of the mode field.
 * @param fmsk Mask of the mode field, 0 for an entry without a mode field.
 * @param val Value written to the mode field.
 * @param agpio AGPIO operation, one of the MT7628_AGPIO_* values.
 */
#define MT7628_PINMUX(reg, shift, fmsk, val, agpio)                                                \
	(((val) << MT7628_PINMUX_VAL_POS) | ((fmsk) << MT7628_PINMUX_FMSK_POS) |                   \
	 ((shift) << MT7628_PINMUX_SHIFT_POS) | ((reg) << MT7628_PINMUX_REG_POS) |                 \
	 ((agpio) << MT7628_PINMUX_AGPIO_POS))

/** @brief Entry for a GPIO1_MODE field. */
#define MT7628_GPIO1(shift, fmsk, val)                                                             \
	MT7628_PINMUX(MT7628_GPIO1_MODE, shift, fmsk, val, MT7628_AGPIO_NONE)
/** @brief Entry for a GPIO1_MODE field of a group on the EPHY P1 to P4 pads. */
#define MT7628_GPIO1_EPHY(shift, fmsk, val)                                                        \
	MT7628_PINMUX(MT7628_GPIO1_MODE, shift, fmsk, val, MT7628_AGPIO_EPHY_P1_P4_DIGITAL)
/** @brief Entry for a GPIO2_MODE field. */
#define MT7628_GPIO2(shift, fmsk, val)                                                             \
	MT7628_PINMUX(MT7628_GPIO2_MODE, shift, fmsk, val, MT7628_AGPIO_NONE)
/** @brief Entry with an AGPIO operation only. */
#define MT7628_AGPIO(op) MT7628_PINMUX(MT7628_GPIO1_MODE, 0, 0, 0, op)

/* --- EPHY P0 pads --- */
/** @brief Ethernet port 0 enabled on its pads. */
#define MT7628_EPHY_P0_ENABLE  MT7628_AGPIO(MT7628_AGPIO_EPHY_P0_ENABLE)
/** @brief Ethernet port 0 disabled. */
#define MT7628_EPHY_P0_DISABLE MT7628_AGPIO(MT7628_AGPIO_EPHY_P0_DISABLE)

/* --- EPHY P1 to P4 pads --- */
/** @brief Ethernet ports 1 to 4 on their pads. */
#define MT7628_EPHY_P1_P4_ANALOG  MT7628_AGPIO(MT7628_AGPIO_EPHY_P1_P4_ANALOG)
/** @brief Digital functions, GPIO 14 to 29, on the pads of Ethernet ports 1 to 4. */
#define MT7628_EPHY_P1_P4_DIGITAL MT7628_AGPIO(MT7628_AGPIO_EPHY_P1_P4_DIGITAL)

/* --- I2S: GPIO 0-3 --- */
/** @brief I2S SDI, SDO, WS and CLK on GPIO 0 to 3. */
#define MT7628_I2S_I2S                                                                             \
	MT7628_PINMUX(MT7628_GPIO1_MODE, 6, 0x3, 0, MT7628_AGPIO_I2S_DIGITAL)
/** @brief GPIO function on the pins of the I2S group. */
#define MT7628_I2S_GPIO MT7628_GPIO1(6, 0x3, 1)

/* --- I2C: GPIO 4-5 --- */
/** @brief I2C SCLK and SD on GPIO 4 and 5. */
#define MT7628_I2C_I2C MT7628_GPIO1(20, 0x3, 0)
/** @brief GPIO function on the pins of the I2C group. */
#define MT7628_I2C_GPIO MT7628_GPIO1(20, 0x3, 1)

/* --- SPI CS1: GPIO 6 --- */
/** @brief SPI CS1 on GPIO 6. */
#define MT7628_SPI_CS1_CS1 MT7628_GPIO1(4, 0x3, 0)
/** @brief GPIO function on the pins of the SPI_CS1 group. */
#define MT7628_SPI_CS1_GPIO MT7628_GPIO1(4, 0x3, 1)

/* --- SPI: GPIO 7-10 --- */
/** @brief SPI CLK, MOSI, MISO and CS0 on GPIO 7 to 10. */
#define MT7628_SPI_SPI MT7628_GPIO1(12, 0x1, 0)
/** @brief GPIO function on the pins of the SPI group. */
#define MT7628_SPI_GPIO MT7628_GPIO1(12, 0x1, 1)

/* --- UART0: GPIO 12-13 --- */
/** @brief UART0 TXD and RXD on GPIO 12 and 13. */
#define MT7628_UART0_UART MT7628_GPIO1(8, 0x3, 0)
/** @brief GPIO function on the pins of the UART0 group. */
#define MT7628_UART0_GPIO MT7628_GPIO1(8, 0x3, 1)

/* --- SPIS: EPHY P1 pads (GPIO 14-17) --- */
/** @brief SPI slave on GPIO 14 to 17. */
#define MT7628_SPIS_SPIS MT7628_GPIO1_EPHY(2, 0x3, 0)
/** @brief GPIO function on the pins of the SPIS group. */
#define MT7628_SPIS_GPIO MT7628_GPIO1_EPHY(2, 0x3, 1)

/* --- PWM0: EPHY P2 pad (GPIO 18) --- */
/** @brief PWM channel 0 on GPIO 18. */
#define MT7628_PWM0_PWM MT7628_GPIO1_EPHY(28, 0x3, 0)
/** @brief GPIO function on the pins of the PWM0 group. */
#define MT7628_PWM0_GPIO MT7628_GPIO1_EPHY(28, 0x3, 1)

/* --- PWM1: EPHY P2 pad (GPIO 19) --- */
/** @brief PWM channel 1 on GPIO 19. */
#define MT7628_PWM1_PWM MT7628_GPIO1_EPHY(30, 0x3, 0)
/** @brief GPIO function on the pins of the PWM1 group. */
#define MT7628_PWM1_GPIO MT7628_GPIO1_EPHY(30, 0x3, 1)

/* --- UART2: EPHY P2 pads (GPIO 20-21) --- */
/** @brief UART2 TXD and RXD on GPIO 20 and 21. */
#define MT7628_UART2_UART MT7628_GPIO1_EPHY(26, 0x3, 0)
/** @brief GPIO function on the pins of the UART2 group. */
#define MT7628_UART2_GPIO MT7628_GPIO1_EPHY(26, 0x3, 1)

/* --- SD: EPHY P3 and P4 pads (GPIO 22-29) --- */
/** @brief SDXC on GPIO 22 to 29. */
#define MT7628_SD_SDXC MT7628_GPIO1_EPHY(10, 0x3, 0)
/** @brief GPIO function on the pins of the SD group. */
#define MT7628_SD_GPIO MT7628_GPIO1_EPHY(10, 0x3, 1)

/* --- WDT: GPIO 38 --- */
/** @brief Watchdog reset output on GPIO 38. */
#define MT7628_WDT_WDT MT7628_GPIO1(14, 0x1, 0)
/** @brief GPIO function on the pins of the WDT group. */
#define MT7628_WDT_GPIO MT7628_GPIO1(14, 0x1, 1)

/* --- UART1: GPIO 45-46 --- */
/** @brief UART1 TXD and RXD on GPIO 45 and 46. */
#define MT7628_UART1_UART MT7628_GPIO1(24, 0x3, 0)
/** @brief GPIO function on the pins of the UART1 group. */
#define MT7628_UART1_GPIO MT7628_GPIO1(24, 0x3, 1)

#endif /* ZEPHYR_INCLUDE_DT_BINDINGS_PINCTRL_MT7628_PINCTRL_H_ */
