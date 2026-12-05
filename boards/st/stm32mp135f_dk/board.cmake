# Copyright (c) 2025 STMicroelectronics
# SPDX-License-Identifier: Apache-2.0

if(CONFIG_BUILD_WITH_TFA)
  # TF-A BL2 boots from the microSD card, or from the host over USB in serial
  # boot, and runs Zephyr as BL32. TF-A has no SP_min on STM32MP13, and
  # AARCH32_SP=optee lets BL2 start a BL32. The SoC packs the FIP with fiptool
  # (soc/st/stm32/stm32mp13x).
  set(TFA_PLAT "stm32mp1")
  set(TFA_EXTRA_ARGS
    "ARCH=aarch32;ARM_ARCH_MAJOR=7;AARCH32_SP=optee"
    "DTB_FILE_NAME=stm32mp135f-dk.dtb;STM32MP_SDMMC=1;STM32MP_USB_PROGRAMMER=1"
    "fiptool"
  )

  # By default TF-A links through gcc with -Wl,-dT. The Zephyr SDK gcc then adds
  # -Tpicolibc.ld, which replaces the TF-A linker script, so link with ld.
  list(APPEND TFA_EXTRA_ARGS "LD=${CROSS_COMPILE}ld.bfd")

  if(CONFIG_TFA_MAKE_BUILD_TYPE_DEBUG)
    set(tfa_build_type debug)
  else()
    set(tfa_build_type release)
  endif()
  set(tfa_bl2 ${CMAKE_BINARY_DIR}/tfa/${TFA_PLAT}/${tfa_build_type}/tf-a-stm32mp135f-dk.stm32)

  if(CONFIG_BOARD_STM32MP135F_DK_FLASH_SD_CARD)
    # Serial boot over USB (SW1 to 000). ST's programmer BL2 and FIP are loaded
    # first, then they write our BL2 and FIP to the card.
    set(programmer_dir ${ZEPHYR_HAL_STM32_MODULE_DIR}/zephyr/blobs/stm32mp13/flash_binaries)
    set(programmer_bl2 ${programmer_dir}/tf-a-stm32mp135f-dk-optee-programmer-usb.stm32)
    set(programmer_fip ${programmer_dir}/fip-stm32mp135f-dk-optee-programmer-usb.bin)
    zephyr_blobs_verify(FILES ${programmer_bl2} ${programmer_fip} REQUIRED)

    set(tfa_fip ${CMAKE_BINARY_DIR}/zephyr/fip.bin)
    configure_file(${BOARD_DIR}/support/flashlayout.tsv.in
                   ${CMAKE_BINARY_DIR}/zephyr/flashlayout.tsv @ONLY
    )
    set_property(TARGET runners_yaml_props_target PROPERTY bin_file flashlayout.tsv)
    board_runner_args(stm32cubeprogrammer "--port=usb1" "--no-reset")
  else()
    # Serial boot over USB (SW1 to 000): the Boot ROM takes BL2 in partition
    # 0x01 and starts it. BL2 then takes the FIP in partition 0x03 and boots it
    # on a DFU detach request.
    set_property(TARGET runners_yaml_props_target PROPERTY bin_file fip.bin)
    board_runner_args(stm32cubeprogrammer "--port=usb1" "--tool-opt=-d ${tfa_bl2} 0x01 -s 0x01"
                      "--download-address=0x03" "--download-modifiers=-detach" "--no-reset"
    )
  endif()
  include(${ZEPHYR_BASE}/boards/common/stm32cubeprogrammer.board.cmake)
endif()

board_runner_args(openocd "--config=${BOARD_DIR}/support/openocd.cfg")

# A reset would lose the DDR configuration, so the OpenOCD configuration has no
# reset and the runner halts instead
board_runner_args(openocd "--cmd-reset-halt=halt")

# west debug loads the image over the running one, in the DDR that the boot
# stage before Zephyr initialized. Turn off the MMU and the caches first, then
# start from the entry point in SVC mode with interrupts masked.
board_runner_args(openocd "--no-load"
                  "--gdb-pre-debug=monitor stm32mp13x_restart_prepare"
                  "--gdb-pre-debug=load" "--gdb-pre-debug=set $cpsr = 0x1d3"
)

include(${ZEPHYR_BASE}/boards/common/openocd-stm32.board.cmake)
