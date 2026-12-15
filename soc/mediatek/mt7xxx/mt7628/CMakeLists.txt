# Copyright (c) 2020, 2021 Antony Pavlov <antonynpavlov@gmail.com>
#
# SPDX-License-Identifier: Apache-2.0

zephyr_compile_options(
  -mips32
  ${TOOLCHAIN_C_FLAGS}
)

zephyr_sources(
  soc.c
  vector.S
)

zephyr_ld_options(
  -mips32
  ${TOOLCHAIN_LD_FLAGS}
)

# The MIPS port only knows the lines of the CPU, see irq.c
if(CONFIG_INTC_MT7628)
  zephyr_sources(irq.c)
  zephyr_ld_options(
    -Wl,--wrap=arch_irq_enable
    -Wl,--wrap=arch_irq_disable
    -Wl,--wrap=arch_irq_is_enabled
  )
endif()

zephyr_include_directories(.)

set(SOC_LINKER_SCRIPT ${ZEPHYR_BASE}/include/zephyr/arch/mips/linker.ld CACHE INTERNAL "")
