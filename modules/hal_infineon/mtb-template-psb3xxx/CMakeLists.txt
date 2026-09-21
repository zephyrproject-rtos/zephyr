# SPDX-FileCopyrightText: Copyright (c) 2026 Infineon Technologies AG,
# SPDX-FileCopyrightText: or an affiliate of Infineon Technologies AG. All rights reserved.
#
# SPDX-License-Identifier: Apache-2.0

set(template_dir ${ZEPHYR_HAL_INFINEON_MODULE_DIR}/mtb-template-psb3xxx)

set(psb3xxx_dir ${template_dir}/files)

zephyr_include_directories(
  ${psb3xxx_dir}
  ${psb3xxx_dir}/devices/include
)
zephyr_library_sources(${psb3xxx_dir}/system_psb3xxx.c)
