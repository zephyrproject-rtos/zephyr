# Copyright (c) 2026 Carlo Caione <ccaione@baylibre.com>
# SPDX-License-Identifier: Apache-2.0

zephyr_library()

zephyr_library_include_directories(../common)

zephyr_library_sources_ifdef(CONFIG_LORA_SX126X_NATIVE
  sx126x.c
  sx126x_hal_common.c
)

if(CONFIG_LORA_SX126X_NATIVE)
  zephyr_library_sources_ifdef(CONFIG_LORA_GFSK sx126x_gfsk.c)
endif()

zephyr_library_sources_ifdef(CONFIG_LORA_SX126X_NATIVE_STANDALONE
  sx126x_hal.c
)

zephyr_library_sources_ifdef(CONFIG_LORA_SX126X_NATIVE_STM32WL
  sx126x_hal_stm32wl.c
)

zephyr_library_sources_ifdef(CONFIG_LORA_SX126X_EMUL sx126x_emul.c)

if(CONFIG_LORA_SX126X_EMUL_AIR_NATIVE)
  zephyr_library_sources(../sx127x/sx127x_air_native.c)
  target_sources(native_simulator INTERFACE
    ${CMAKE_CURRENT_SOURCE_DIR}/../sx127x/sx127x_air_native_bottom.c
  )
endif()
