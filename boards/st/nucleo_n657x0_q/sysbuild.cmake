# SPDX-License-Identifier: Apache-2.0
# Copyright (c) 2026  Gaiaochos

if(SB_CONFIG_BOOTLOADER_MCUBOOT)
  set_target_properties(mcuboot PROPERTIES BOARD nucleo_n657x0_q/stm32n657xx/fsbl)

  if(SB_CONFIG_MCUBOOT_MODE_RAM_LOAD OR SB_CONFIG_MCUBOOT_MODE_RAM_LOAD_WITH_REVERT)
    # Hand the running slot to the application through retained RAM
    set_config_bool(mcuboot CONFIG_RETAINED_MEM y)
    set_config_bool(mcuboot CONFIG_RETENTION y)
    set_config_bool(mcuboot CONFIG_BOOT_SHARE_DATA y)
    set_config_bool(mcuboot CONFIG_BOOT_SHARE_DATA_BOOTINFO y)
    set_config_bool(mcuboot CONFIG_BOOT_SHARE_BACKEND_RETENTION y)
  endif()
endif()
