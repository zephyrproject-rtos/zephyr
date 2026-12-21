# Copyright (c) 2026 Baochip contributors
# SPDX-License-Identifier: Apache-2.0

if(CONFIG_BOARD_DABAO_BAO1X_VEX)
  set(SUPPORTED_EMU_PLATFORMS renode)
  set(RENODE_SCRIPT ${CMAKE_CURRENT_LIST_DIR}/support/dabao.resc)
  set(RENODE_UART sysbus.uart2)

  include(${ZEPHYR_BASE}/boards/common/renode.board.cmake)
endif()

if(CONFIG_BAO1X_SIGNED_UF2)
  include(${ZEPHYR_BASE}/boards/common/dabao.board.cmake)
endif()
