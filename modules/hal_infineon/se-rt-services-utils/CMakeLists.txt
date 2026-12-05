# SPDX-FileCopyrightText: Copyright (c) 2026 Infineon Technologies AG,
# SPDX-FileCopyrightText: or an affiliate of Infineon Technologies AG. All rights reserved.
#
# SPDX-License-Identifier: Apache-2.0

set(se_rt_dir ${ZEPHYR_HAL_INFINEON_MODULE_DIR}/se-rt-services-utils)

zephyr_include_directories(${se_rt_dir})
zephyr_library_sources(
  ${se_rt_dir}/ifx_se_crc32.c
  ${se_rt_dir}/ifx_se_fih.c
  ${se_rt_dir}/ifx_se_platform.c
  ${se_rt_dir}/ifx_se_syscall.c
  ${se_rt_dir}/ifx_se_syscall_builtin.c
)
