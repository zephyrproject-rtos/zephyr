# Copyright (c) 2026 MASSDRIVER EI (massdriver.space)
#
# SPDX-License-Identifier: Apache-2.0

# Bootheader generation as a flashable sysbuild target
if(SB_CONFIG_BOOTHEADER_GENERATION)

  # When using a bootloader, the first image is not the main image
  set(bootheader_source_image ${DEFAULT_IMAGE})
  get_property(sysbuild_images GLOBAL PROPERTY sysbuild_images)
  foreach(image ${sysbuild_images})
    get_target_property(image_type ${image} APP_TYPE)
    if("${image_type}" STREQUAL "BOOTLOADER")
      set(bootheader_source_image ${image})
      break()
    endif()
  endforeach()

  ExternalZephyrProject_Add(
    APPLICATION bootheader
    SOURCE_DIR ${CMAKE_CURRENT_LIST_DIR}/bootheader
  )

  ExternalProject_Get_Property(${bootheader_source_image} BINARY_DIR)
  set(bootheader_FIRST_BUILD_DIR ${BINARY_DIR} CACHE PATH "First image build directory" FORCE)

  sysbuild_add_dependencies(CONFIGURE bootheader ${bootheader_source_image})
  add_dependencies(bootheader ${bootheader_source_image})

endif()
