# Copyright (c) 2026 Beken Corporation
# SPDX-License-Identifier: Apache-2.0

zephyr_include_directories(.)
zephyr_sources(soc.c)
zephyr_sources_ifdef(CONFIG_SOC_BK7258_IPC_HEARTBEAT soc_ipc.c)

set(SOC_LINKER_SCRIPT ${ZEPHYR_BASE}/include/zephyr/arch/arm/cortex_m/scripts/linker.ld CACHE INTERNAL "")

if(CONFIG_BUILD_OUTPUT_BIN)
  set(BK_APP_CRC ${PROJECT_BINARY_DIR}/${KERNEL_NAME}.crc.bin)

  set_property(GLOBAL APPEND PROPERTY extra_post_build_commands
    COMMAND ${PYTHON_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/bkimage.py crc
            ${KERNEL_BIN_NAME} ${KERNEL_NAME}.crc.bin
  )
  set_property(GLOBAL APPEND PROPERTY extra_post_build_byproducts ${BK_APP_CRC})

  if(CONFIG_SOC_BK7258_VENDOR_FIRMWARE)
    set_target_properties(runners_yaml_props_target PROPERTIES bin_file ${BK_APP_CRC})
  else()
    set(BK_FIRST_STAGE_OBJ ${CMAKE_CURRENT_BINARY_DIR}/bk7258_first_stage.o)
    set(BK_FIRST_STAGE_ELF ${CMAKE_CURRENT_BINARY_DIR}/bk7258_first_stage.elf)
    set(BK_FIRST_STAGE_BIN ${CMAKE_CURRENT_BINARY_DIR}/bk7258_first_stage.bin)
    set(BK_FIRST_STAGE_CRC ${CMAKE_CURRENT_BINARY_DIR}/bk7258_first_stage.crc.bin)
    set(BK_FULL_BIN ${PROJECT_BINARY_DIR}/${KERNEL_NAME}_full.bin)

    set(BK_FIRST_STAGE_FLAGS -mcpu=cortex-m33 -mthumb -mabi=aapcs -mfloat-abi=soft)

    add_custom_command(
      OUTPUT ${BK_FIRST_STAGE_CRC}
      COMMAND ${CMAKE_C_COMPILER} ${BK_FIRST_STAGE_FLAGS} -c
              ${CMAKE_CURRENT_SOURCE_DIR}/first_stage.S -o ${BK_FIRST_STAGE_OBJ}
      COMMAND ${CMAKE_C_COMPILER} ${BK_FIRST_STAGE_FLAGS} -nostdlib -nostartfiles
              -T ${CMAKE_CURRENT_SOURCE_DIR}/first_stage.ld -Wl,--build-id=none
              -o ${BK_FIRST_STAGE_ELF} ${BK_FIRST_STAGE_OBJ}
      COMMAND ${CMAKE_OBJCOPY} -O binary ${BK_FIRST_STAGE_ELF} ${BK_FIRST_STAGE_BIN}
      COMMAND ${PYTHON_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/bkimage.py crc
              ${BK_FIRST_STAGE_BIN} ${BK_FIRST_STAGE_CRC}
      DEPENDS ${CMAKE_CURRENT_SOURCE_DIR}/first_stage.S
              ${CMAKE_CURRENT_SOURCE_DIR}/first_stage.ld
              ${CMAKE_CURRENT_SOURCE_DIR}/bkimage.py
      BYPRODUCTS ${BK_FIRST_STAGE_OBJ} ${BK_FIRST_STAGE_ELF} ${BK_FIRST_STAGE_BIN}
      COMMENT "Building BK7258 first stage"
    )

    add_custom_target(bk7258_first_stage DEPENDS ${BK_FIRST_STAGE_CRC})
    add_dependencies(${ZEPHYR_CURRENT_LIBRARY} bk7258_first_stage)

    add_custom_command(
      OUTPUT ${BK_FULL_BIN}
      COMMAND ${PYTHON_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/bkimage.py merge
              --first-stage ${BK_FIRST_STAGE_CRC} --app ${BK_APP_CRC}
              --out ${BK_FULL_BIN}
      DEPENDS ${BK_FIRST_STAGE_CRC} ${BK_APP_CRC}
      COMMENT "Merging BK7258 flash image"
    )
    add_custom_target(bk7258_full_image ALL DEPENDS ${BK_FULL_BIN})

    set_target_properties(runners_yaml_props_target PROPERTIES bin_file ${BK_FULL_BIN})
  endif()
endif()
