# SPDX-License-Identifier: Apache-2.0
if(BOARD_REVISION STREQUAL "2.0.0" AND
   BOARD_QUALIFIERS STREQUAL "nrf54lm20a/cpuapp/ns")
  message(FATAL_ERROR
    "The XIAO nRF54LM20A revision 2.0.0 does not support the cpuapp/ns target. "
    "Use the secure cpuapp target instead."
  )
endif()

list(APPEND EXTRA_DTC_FLAGS "-Wno-unique_unit_address_if_enabled")
