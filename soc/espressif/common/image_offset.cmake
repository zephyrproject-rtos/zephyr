# Copyright (c) 2026 Espressif Systems (Shanghai) Co., Ltd.
# SPDX-License-Identifier: Apache-2.0

# Return in <out_var> the flash offset of the application image
function(espressif_image_offset out_var)
  if(CONFIG_SOC_FAMILY_ESPRESSIF_SIMPLE_BOOT AND NOT CONFIG_SOC_FAMILY_ESPRESSIF_LPCORE_TARGET)
    dt_nodelabel(image_part_path NODELABEL "boot_partition")
  else()
    dt_chosen(image_part_path PROPERTY "zephyr,code-partition")
  endif()
  dt_reg_addr(image_off PATH ${image_part_path})

  if(DEFINED CONFIG_BUILD_OUTPUT_ADJUST_LMA)
    math(EXPR image_off "${image_off} + ${CONFIG_BUILD_OUTPUT_ADJUST_LMA}" OUTPUT_FORMAT HEXADECIMAL)
  endif()

  set(${out_var} ${image_off} PARENT_SCOPE)
endfunction()
