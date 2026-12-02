# SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
# SPDX-License-Identifier: Apache-2.0

zephyr_sources(soc.c)

zephyr_include_directories(
  "${ZEPHYR_HAL_BOUFFALOLAB_MODULE_DIR}/include"
  "${ZEPHYR_HAL_BOUFFALOLAB_MODULE_DIR}/include/bouffalolab/bl61x"
)
zephyr_include_directories_ifdef(CONFIG_PINCTRL_BFLB "${ZEPHYR_BASE}/soc/bflb/common")
add_subdirectory_ifdef(CONFIG_WIFI_QCR373 wifi)
set(SOC_LINKER_SCRIPT "${ZEPHYR_BASE}/include/zephyr/arch/riscv/common/linker.ld"
  CACHE INTERNAL "SoC linker script"
)
