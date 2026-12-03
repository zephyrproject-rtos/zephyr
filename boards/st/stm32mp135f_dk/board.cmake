# Copyright (c) 2025 STMicroelectronics
# SPDX-License-Identifier: Apache-2.0

if(CONFIG_BUILD_WITH_TFA)
  # TF-A BL2 runs Zephyr as BL32. BL2 itself comes from the microSD card, or
  # from the host over USB in serial boot. TF-A has no SP_min for STM32MP13;
  # AARCH32_SP=optee makes BL2 load and start a BL32. The FIP is packed in
  # soc/st/stm32/stm32mp13x.
  set(TFA_PLAT "stm32mp1")
  set(TFA_EXTRA_ARGS
    "ARCH=aarch32;ARM_ARCH_MAJOR=7;AARCH32_SP=optee"
    "DTB_FILE_NAME=stm32mp135f-dk.dtb;STM32MP_SDMMC=1;STM32MP_USB_PROGRAMMER=1"
    "fiptool"
  )

  # TF-A links through gcc by default and passes its linker script with -Wl,-dT.
  # The Zephyr SDK gcc adds -Tpicolibc.ld, which overrides that script, so call
  # ld directly.
  list(APPEND TFA_EXTRA_ARGS "LD=${CROSS_COMPILE}ld.bfd")

  # Serial boot over USB (SW1 to 000): the Boot ROM takes BL2 in partition 0x01
  # and starts it. BL2 then takes the FIP in partition 0x03 and boots it on a
  # DFU detach request.
  if(CONFIG_TFA_MAKE_BUILD_TYPE_DEBUG)
    set(tfa_build_type debug)
  else()
    set(tfa_build_type release)
  endif()
  set(tfa_bl2 ${CMAKE_BINARY_DIR}/tfa/${TFA_PLAT}/${tfa_build_type}/tf-a-stm32mp135f-dk.stm32)
  set_property(TARGET runners_yaml_props_target PROPERTY bin_file fip.bin)
  board_runner_args(stm32cubeprogrammer "--port=usb1" "--tool-opt=-d ${tfa_bl2} 0x01 -s 0x01"
                    "--download-address=0x03" "--download-modifiers=-detach" "--no-reset"
  )
  include(${ZEPHYR_BASE}/boards/common/stm32cubeprogrammer.board.cmake)
endif()

board_runner_args(openocd "--config=${BOARD_DIR}/support/openocd.cfg")

# A reset would undo the DDR setup, so openocd.cfg has no reset and the runner
# only halts the CPU.
board_runner_args(openocd "--cmd-reset-halt=halt")

# west debug cannot set up the DDR, so it loads the image over the one already
# running. It turns off the MMU and the caches first, then starts at the entry
# point in SVC mode with interrupts masked.
board_runner_args(openocd "--no-load"
                  "--gdb-pre-debug=monitor stm32mp13x_restart_prepare"
                  "--gdb-pre-debug=load" "--gdb-pre-debug=set $cpsr = 0x1d3"
)

include(${ZEPHYR_BASE}/boards/common/openocd-stm32.board.cmake)
