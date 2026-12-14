# zrouter

<p align="center">
  <img src="doc/images/zrouter-logo.svg" alt="zrouter logo" width="160">
</p>

Router firmware on Zephyr. For now an out-of-tree module with the MediaTek
MT7628 SoC (MIPS 24KEc) and the TP-Link TL-WA850RE v6 board (`wa850re_v6`).

## Layout

- `soc/mediatek/mt7xxx`: SoC family, series and the MT7628 SoC
- `dts/mips/mediatek/mt7628.dtsi`, `dts/bindings`: devicetree
- `boards/tplink/wa850re_v6`: board, with its documentation in `doc/index.rst`
- `drivers/cache`: MIPS32 cache driver behind the Zephyr cache API
- `drivers/gpio`: GPIO banks
- `drivers/pinctrl`: pin controller
- `drivers/spi`: SPI controller
- `drivers/ethernet`: frame engine Ethernet driver, with the MDIO bus in
  `mdio` and the embedded PHYs in `phy`
- `drivers/wifi`: Wi-Fi radio bring-up (firmware and calibration data only,
  no network interface yet)

## Build

From a west workspace with upstream Zephyr:

    west build -b wa850re_v6 zephyr/samples/hello_world -- \
        -DZEPHYR_EXTRA_MODULES=/path/to/zrouter

A networking application also needs `CONFIG_ETH_DRIVER=y`, and
`CONFIG_ETH_PHY_DRIVER=y` for the embedded PHYs.

Loading the image on the board is described in the board documentation.

`CONFIG_WIFI=y` needs the radio firmware `mt7628_e1.bin` and `mt7628_e2.bin`
in `zephyr/blobs/wifi`. They are not part of this repository; the OpenWrt
mt76 repository carries them in its `firmware` directory.

## Exception vector and caches

The MIPS arch code copies the exception vector to `0x80000180` through the
data cache. `soc.c` writes it back to memory and invalidates the instruction
cache lines in `soc_early_init_hook()`, before interrupts are enabled.
