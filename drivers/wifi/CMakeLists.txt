# SPDX-FileCopyrightText: 2026 Muhammad Waleed Badar
# SPDX-License-Identifier: Apache-2.0

zephyr_library()
zephyr_library_property(ALLOW_EMPTY TRUE)
zephyr_library_sources_ifdef(CONFIG_WIFI_MT7628 wifi_mt7628.c)
zephyr_library_link_libraries_ifdef(CONFIG_WIFI_NM_WPA_SUPPLICANT hostap)

if(CONFIG_WIFI_MT7628)
  set(fw_dir ${ZEPHYR_ZEPHYR_MT7628_MODULE_DIR}/zephyr/blobs/wifi)
  set(gen_dir ${ZEPHYR_BINARY_DIR}/include/generated)

  foreach(rev e1 e2)
    if(NOT EXISTS ${fw_dir}/mt7628_${rev}.bin)
      message(FATAL_ERROR "Radio firmware ${fw_dir}/mt7628_${rev}.bin is missing, see README.md")
    endif()
    generate_inc_file_for_target(
      ${ZEPHYR_CURRENT_LIBRARY}
      ${fw_dir}/mt7628_${rev}.bin
      ${gen_dir}/mt7628_${rev}.bin.inc
    )
  endforeach()
endif()
