# Copyright 2026 Morse Micro
# SPDX-License-Identifier: Apache-2.0

if(CONFIG_HAS_MORSEMICRO_FNO)
  set(mmfno_dir ${ZEPHYR_HAL_MORSEMICRO_MODULE_DIR}/fno)

  zephyr_include_directories(${mmfno_dir}/include)

  zephyr_library_named(hal_morsemicro_fno)
  zephyr_library_sources(
    ${mmfno_dir}/src/mmbuf.c
    ${mmfno_dir}/src/mmfno.c
    ${mmfno_dir}/src/mmfno_llc.c
    ${mmfno_dir}/src/mmfno_m2m.c
    ${mmfno_dir}/src/mmfno_ser_common.c
    ${mmfno_dir}/src/mmfno_slip.c
    ${mmfno_dir}/src/autogen/mmfno_api.c
    ${mmfno_dir}/src/autogen/mmfno_ser.c
  )
  zephyr_library_compile_definitions(_POSIX_C_SOURCE=200809L)
endif()
