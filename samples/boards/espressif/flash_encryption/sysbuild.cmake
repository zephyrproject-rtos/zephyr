# Copyright (c) 2026 Espressif Systems (Shanghai) Co., Ltd.
# SPDX-License-Identifier: Apache-2.0

# Apply write-block-size 32 to MCUboot (required for flash encryption).
# Do not use sysbuild/mcuboot/ for this: that directory becomes
# APPLICATION_CONFIG_DIR and requires a prj.conf that would replace MCUboot's.
# Image vars must be CACHE INTERNAL so sysbuild exports them to the image.
#
# Overlay naming matches boards/*.overlay:
#   <board>_<cpu>.overlay  (e.g. esp32c5_devkitc_hpcore.overlay)
#   <board>.overlay        (e.g. esp32c3_devkitc.overlay)

set(FLASH_ENCRYPTION_BOARD_DIR ${CMAKE_CURRENT_LIST_DIR}/boards)

set(flash_encryption_mcuboot_overlay "")
if(BOARD_QUALIFIERS)
  string(REGEX REPLACE ".*/" "" flash_encryption_cpu "${BOARD_QUALIFIERS}")
  set(flash_encryption_candidate
      ${FLASH_ENCRYPTION_BOARD_DIR}/${BOARD}_${flash_encryption_cpu}.overlay)
  if(EXISTS ${flash_encryption_candidate})
    set(flash_encryption_mcuboot_overlay ${flash_encryption_candidate})
  endif()
endif()

if(NOT flash_encryption_mcuboot_overlay)
  set(flash_encryption_candidate
      ${FLASH_ENCRYPTION_BOARD_DIR}/${BOARD}.overlay)
  if(EXISTS ${flash_encryption_candidate})
    set(flash_encryption_mcuboot_overlay ${flash_encryption_candidate})
  endif()
endif()

if(flash_encryption_mcuboot_overlay)
  list(APPEND mcuboot_EXTRA_DTC_OVERLAY_FILE ${flash_encryption_mcuboot_overlay})
  list(REMOVE_DUPLICATES mcuboot_EXTRA_DTC_OVERLAY_FILE)
  set(mcuboot_EXTRA_DTC_OVERLAY_FILE "${mcuboot_EXTRA_DTC_OVERLAY_FILE}"
      CACHE INTERNAL "Flash encryption DT overlay for MCUboot"
  )
endif()
