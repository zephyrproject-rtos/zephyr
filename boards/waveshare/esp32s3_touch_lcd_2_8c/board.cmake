# SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
# SPDX-License-Identifier: Apache-2.0

include(${ZEPHYR_BASE}/boards/common/esp32.board.cmake)

if(CONFIG_BOARD_ESP32S3_TOUCH_LCD_2_8C_ESP32S3_PROCPU)
  include(${ZEPHYR_BASE}/boards/common/openocd.board.cmake)
endif()
