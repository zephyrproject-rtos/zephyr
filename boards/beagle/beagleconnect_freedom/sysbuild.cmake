# Copyright (c) 2026 Ayush Singh, BeagleBoard.org Foundation
# SPDX-License-Identifier: Apache-2.0

# The primary slot is in internal flash (8 KiB sectors) and the secondary slot is
# on the external SPI NOR (4 KiB sectors). Swap using offset and swap using move
# both require all sectors of both slots to be the same size, so use a common
# 8 KiB logical sector in those modes. For swap using offset, the application
# must use the same size, see IMG_CUSTOM_SECTOR_SIZE in Kconfig.defconfig.
if(SB_CONFIG_MCUBOOT_MODE_SWAP_USING_OFFSET OR SB_CONFIG_MCUBOOT_MODE_SWAP_USING_MOVE)
  set_config_int(mcuboot CONFIG_MCUBOOT_LOGICAL_SECTOR_SIZE 0x2000)
endif()
