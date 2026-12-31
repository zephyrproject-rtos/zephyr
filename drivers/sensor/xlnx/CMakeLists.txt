# SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
# SPDX-License-Identifier: Apache-2.0

if(CONFIG_ZYNQ7000_XADC)
  zephyr_library()
  zephyr_library_sources(zynq7000_xadc.c)
endif()
