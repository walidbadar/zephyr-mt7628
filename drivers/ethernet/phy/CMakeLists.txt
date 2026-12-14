# SPDX-FileCopyrightText: 2026 Muhammad Waleed Badar
# SPDX-License-Identifier: Apache-2.0

zephyr_library()
zephyr_library_property(ALLOW_EMPTY TRUE)
zephyr_library_include_directories(${ZEPHYR_BASE}/drivers/ethernet/phy)
zephyr_library_sources_ifdef(CONFIG_PHY_MEDIATEK_MT7628 phy_mediatek_mt7628.c)
