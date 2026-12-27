# Copyright (c) 2026 Carlo Caione <ccaione@baylibre.com>
# SPDX-License-Identifier: Apache-2.0

zephyr_sources_ifdef(CONFIG_LORA_FAKE lora_fake.c)

# zephyr-keep-sorted-start
add_subdirectory_ifdef(CONFIG_LORA_LR11XX_NATIVE lr11xx)
add_subdirectory_ifdef(CONFIG_LORA_NATIVE_RADIO common)
# zephyr-keep-sorted-stop

if(CONFIG_LORA_SX126X_NATIVE OR CONFIG_LORA_SX126X_EMUL)
  add_subdirectory(sx126x)
endif()

if(CONFIG_LORA_SX127X_NATIVE OR CONFIG_LORA_SX127X_EMUL)
  add_subdirectory(sx127x)
endif()
