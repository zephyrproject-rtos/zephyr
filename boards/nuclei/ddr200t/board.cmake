# Copyright (c) 2026 Chingbin Li
# SPDX-License-Identifier: Apache-2.0

if(NOT DEFINED NUCLEI_OPENOCD)
  message(WARNING
    "Nuclei OpenOCD not specified. `west flash` and `west debug` will not work. "
    "Pass -DNUCLEI_OPENOCD=/path/to/openocd at build time to enable them.")
else()
  board_runner_args(nuclei_openocd
    "--nuclei-openocd=${NUCLEI_OPENOCD}"
    "--board-cfg=${BOARD_DIR}/support/openocd_hbirdv2.cfg"
  )
endif()

board_set_flasher_ifnset(nuclei_openocd)
board_set_debugger_ifnset(nuclei_openocd)

board_finalize_runner_args(nuclei_openocd)
