# SPDX-License-Identifier: Apache-2.0

zephyr_include_directories(.)

zephyr_sources(
  soc_irq.S
  soc_common_irq.c
  vector.S
  )

# For the controller of a third level interrupt
set_property(SOURCE soc_common_irq.c TARGET_DIRECTORY zephyr APPEND PROPERTY
  INCLUDE_DIRECTORIES ${ZEPHYR_BASE}/arch/common/include
)
