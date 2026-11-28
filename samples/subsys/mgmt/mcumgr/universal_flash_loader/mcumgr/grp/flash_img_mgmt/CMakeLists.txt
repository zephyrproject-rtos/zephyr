# Copyright (c) 2026 MASSDRIVER EI (massdriver.space)
#
# SPDX-License-Identifier: Apache-2.0
#

target_sources(app PRIVATE
  src/zephyr_flash_img_mgmt.c
  src/flash_img_mgmt.c
)

target_sources_ifdef(CONFIG_MCUMGR_GRP_FLASH_IMG_MIMIC_IMG_MGMT app PRIVATE
  src/flash_img_img_mgmt.c
)

zephyr_include_directories(include)
