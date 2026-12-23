# SPDX-FileCopyrightText: Copyright (c) 2026 Infineon Technologies AG,
# SPDX-FileCopyrightText: or an affiliate of Infineon Technologies AG. All rights reserved.
#
# SPDX-License-Identifier: Apache-2.0

zephyr_include_directories(${ZEPHYR_BASE}/soc/infineon/common/include)
add_subdirectory(${CONFIG_SOC_SERIES})
zephyr_include_directories(${CMAKE_CURRENT_SOURCE_DIR}/common)
