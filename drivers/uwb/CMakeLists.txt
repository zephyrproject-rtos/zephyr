# Copyright (c) 2026 A Blue Thing In The Cloud S.L.U.
# SPDX-License-Identifier: Apache-2.0

zephyr_library()
zephyr_library_sources(dw3110.c)
zephyr_library_include_directories(${ZEPHYR_HAL_QORVO_MODULE_DIR}/dwt_uwb_driver)
