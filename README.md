# zephyr-mt7628

<p align="center">
  <img src="doc/images/logo.svg" alt="zephyr-mt7628 logo" width="160">
</p>

MediaTek MT7628 SoC (MIPS 24KEc) and the TP-Link TL-WA850RE v6 (`wa850re_v6`) board
support package.

## Layout

- `soc/mediatek/mt7xxx`: SoC family, series and the MT7628 SoC
- `dts/mips/mediatek/mt7628.dtsi`, `dts/bindings`: devicetree
- `boards/tplink/wa850re_v6`: board, with its documentation in `doc/index.rst`
- `drivers/cache`: MIPS32 cache driver behind the Zephyr cache API
- `drivers/dma`: generic DMA controller
- `drivers/gpio`: GPIO banks
- `drivers/i2s`: I2S controller (transmit only), fed through the DMA controller
- `drivers/interrupt_controller`: interrupt controller of the peripherals
- `drivers/pinctrl`: pin controller
- `drivers/spi`: SPI controller
- `drivers/ethernet`: frame engine Ethernet driver, with the MDIO bus in
  `mdio` and the embedded PHYs in `phy`
- `drivers/wifi`: Wi-Fi radio, as a station (open or WPA2 with the
  supplicant) or an open access point

## Build

From a west workspace with upstream Zephyr:

    west build -b wa850re_v6 zephyr/samples/hello_world -- \
        -DZEPHYR_EXTRA_MODULES=/path/to/zephyr-mt7628

A networking application also needs `CONFIG_ETH_DRIVER=y`, and
`CONFIG_ETH_PHY_DRIVER=y` for the embedded PHYs.

Loading the image on the board is described in the board documentation.

`CONFIG_WIFI=y` needs the radio firmware, which is not part of this
repository. Fetch it into `zephyr/blobs/wifi` with:

```
ZEPHYR_EXTRA_MODULES=<path to zephyr-mt7628> west blobs fetch zephyr-mt7628
```

Its license is in `zephyr/blobs/license.txt`.

## Exception vector and caches

The MIPS arch code copies the exception vector to `0x80000180` through the
data cache. `soc.c` writes it back to memory and invalidates the instruction
cache lines in `soc_early_init_hook()`, before interrupts are enabled.
