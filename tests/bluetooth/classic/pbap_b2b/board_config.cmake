# SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
# SPDX-License-Identifier: Apache-2.0

if(BOARD MATCHES "^mimxrt1170_evk(@B)?/mimxrt1176/cm7$")
  set(pbap_board_config "${CMAKE_CURRENT_LIST_DIR}/boards/mimxrt1170_evk_mimxrt1176_cm7_B")
  list(PREPEND EXTRA_CONF_FILE "${pbap_board_config}.conf")
  list(PREPEND EXTRA_DTC_OVERLAY_FILE "${pbap_board_config}.overlay")
endif()
