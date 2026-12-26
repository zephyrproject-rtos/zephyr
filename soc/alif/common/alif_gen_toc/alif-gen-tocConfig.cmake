# Copyright (c) 2026 Analog Devices Inc
# SPDX-License-Identifier: Apache-2.0

set(alif-gen-toc_EXECUTABLE ${ALIF_GEN_TOC})

if(CONFIG_BUILD_OUTPUT_BIN AND
  NOT CONFIG_BOOTLOADER_MCUBOOT AND
  DEFINED alif-gen-toc_SE_DEVICE
)
  if(alif-gen-toc_SE_DEVICE MATCHES "_HP")
    set(alif_core rtss_hp)
  elseif(alif-gen-toc_SE_DEVICE MATCHES "_HE")
    set(alif_core rtss_he)
  else()
    message(FATAL_ERROR "ALIF TOC generation not supported for ${alif-gen-toc_SE_DEVICE}")
  endif()

  if(CONFIG_FLASH_USES_MAPPED_PARTITION)
    dt_chosen(alif_code_partition PROPERTY "zephyr,code-partition")
    dt_reg_addr(alif_flash_addr PATH "${alif_code_partition}")
  else()
    math(EXPR alif_flash_addr
      "${CONFIG_FLASH_BASE_ADDRESS} + ${CONFIG_FLASH_LOAD_OFFSET}"
      OUTPUT_FORMAT HEXADECIMAL
    )
  endif()

  set(alif_atoc_hex ${PROJECT_BINARY_DIR}/${KERNEL_NAME}_atoc.hex)

  dt_chosen(flash_node PROPERTY "zephyr,flash")
  dt_reg_size(flash_size PATH ${flash_node})
  set_property(GLOBAL APPEND PROPERTY extra_post_build_commands
    COMMAND ${PYTHON_EXECUTABLE} ${ZEPHYR_BASE}/soc/alif/common/alif_gen_toc/alif_gen_toc.py
    --tools-dir $ENV{ALIF_SE_TOOLS_DIR}
    --bin ${PROJECT_BINARY_DIR}/${KERNEL_BIN_NAME}
    --device ${alif-gen-toc_SE_DEVICE}
    --core ${alif_core}
    --address ${alif_flash_addr}
    --flash-size ${flash_size}
    --hex ${alif_atoc_hex}
  )
  set_property(GLOBAL APPEND PROPERTY extra_post_build_byproducts ${alif_atoc_hex})
  set_property(TARGET runners_yaml_props_target PROPERTY hex_file ${alif_atoc_hex})
endif()
