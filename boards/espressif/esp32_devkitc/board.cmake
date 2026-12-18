# Copyright (c) 2023 Espressif Systems (Shanghai) Co., Ltd.
# SPDX-License-Identifier: Apache-2.0

include(${ZEPHYR_BASE}/boards/common/esp32.board.cmake)
include(${ZEPHYR_BASE}/boards/common/openocd.board.cmake)

if(CONFIG_ESPRESSIF_QEMU_TARGET AND NOT CONFIG_MCUBOOT)
  include(${ZEPHYR_BASE}/boards/espressif/common/esp_qemu.cmake)
endif()
