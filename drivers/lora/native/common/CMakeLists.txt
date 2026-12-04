# Copyright (c) 2026 Carlo Caione <ccaione@baylibre.com>
# SPDX-License-Identifier: Apache-2.0

zephyr_library()

zephyr_library_sources(lora_radio.c)

zephyr_library_sources_ifdef(CONFIG_LORA_LR_HAL lora_lr_hal.c)
