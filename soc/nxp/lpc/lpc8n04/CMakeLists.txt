# SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
# SPDX-License-Identifier: Apache-2.0

zephyr_include_directories(.)

zephyr_sources(soc.c)

# The boot ROM only starts an image whose first eight vector table words sum to zero.
if(CONFIG_BUILD_OUTPUT_HEX)
  set_property(GLOBAL APPEND PROPERTY extra_post_build_commands
    COMMAND lpc_checksum -f hex ${CMAKE_BINARY_DIR}/zephyr/${KERNEL_HEX_NAME}
  )
endif()
if(CONFIG_BUILD_OUTPUT_BIN)
  set_property(GLOBAL APPEND PROPERTY extra_post_build_commands
    COMMAND lpc_checksum -f bin ${CMAKE_BINARY_DIR}/zephyr/${KERNEL_BIN_NAME}
  )
endif()

set(SOC_LINKER_SCRIPT ${ZEPHYR_BASE}/include/zephyr/arch/arm/cortex_m/scripts/linker.ld CACHE INTERNAL "")
