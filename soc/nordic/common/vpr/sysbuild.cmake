# Copyright (c) 2026 Nordic Semiconductor ASA
# SPDX-License-Identifier: Apache-2.0

# nrf_vpr_launcher_embed_image(LAUNCHER <image> VPR <image>)
#
# Compile the code of the VPR image into the launcher image, if the VPR image requests it
# (CONFIG_SOC_NRF_VPR_CODE_C_ARRAY, which a VPR image that does not execute from non-volatile memory
# selects). In that case the VPR image is also not flashed on its own.
#
# The VPR image generates a C source file with its zephyr.bin (see bin2c.py) in its build. This
# function makes sure that the VPR image is configured and built before the launcher image. Whether
# the file is used is decided when the launcher image is configured, see
# nrf_vpr_launcher_embed_image.cmake, since the Kconfig of the VPR image is not known earlier.
#
function(nrf_vpr_launcher_embed_image)
  cmake_parse_arguments(NVLEI "" "LAUNCHER;VPR" "" ${ARGN})
  zephyr_check_arguments_required_all(nrf_vpr_launcher_embed_image NVLEI LAUNCHER VPR)

  foreach(image ${NVLEI_LAUNCHER} ${NVLEI_VPR})
    if(NOT TARGET ${image})
      message(FATAL_ERROR "nrf_vpr_launcher_embed_image(): image ${image} does not exist.")
    endif()
  endforeach()

  set_property(TARGET ${NVLEI_LAUNCHER} APPEND PROPERTY IMAGE_CONF_SCRIPT
               ${CMAKE_CURRENT_FUNCTION_LIST_DIR}/nrf_vpr_launcher_embed_image.cmake)
  set_property(TARGET ${NVLEI_LAUNCHER} APPEND PROPERTY NRF_VPR_IMAGES ${NVLEI_VPR})

  # Configure order (VPR image has to be configured before the launcher) and build order (the
  # generated file has to exist when the launcher is built).
  sysbuild_add_dependencies(CONFIGURE ${NVLEI_LAUNCHER} ${NVLEI_VPR})
  add_dependencies(${NVLEI_LAUNCHER} ${NVLEI_VPR})
endfunction()

# nrf_vpr_launcher_embed_added_images(LAUNCHER <image>)
#
# Same as nrf_vpr_launcher_embed_image(), for the VPR images (cpuflpr, cpuppr board targets) which
# are added to the build by the application, e.g. by its sysbuild.cmake, so they are not known
# yet.
#
# The images are looked up once all of them are added, right before sysbuild orders them for
# configuration, so the VPR images are configured before the launcher image without any action
# from the application. Sysbuild has no hook for that, the sysbuild_images list is watched instead.
function(nrf_vpr_launcher_embed_added_images)
  cmake_parse_arguments(NVLEAI "" "LAUNCHER" "" ${ARGN})
  zephyr_check_arguments_required_all(nrf_vpr_launcher_embed_added_images NVLEAI LAUNCHER)

  set_property(GLOBAL PROPERTY NRF_VPR_ADDED_IMAGES_LAUNCHER ${NVLEAI_LAUNCHER})
  variable_watch(IMAGES nrf_vpr_launcher_images_added)
endfunction()

# Called when the list of all sysbuild images (IMAGES) is set, see sysbuild_images.cmake.
function(nrf_vpr_launcher_images_added variable access)
  if(NOT access STREQUAL "MODIFIED_ACCESS")
    return()
  endif()

  get_property(launcher GLOBAL PROPERTY NRF_VPR_ADDED_IMAGES_LAUNCHER)
  if(NOT launcher)
    return()
  endif()
  # Only the first time.
  set_property(GLOBAL PROPERTY NRF_VPR_ADDED_IMAGES_LAUNCHER)

  get_property(images GLOBAL PROPERTY sysbuild_images)
  foreach(image ${images})
    get_target_property(board ${image} BOARD)
    if(NOT image STREQUAL launcher AND board MATCHES "/cpu(flpr|ppr)(/|$)")
      nrf_vpr_launcher_embed_image(LAUNCHER ${launcher} VPR ${image})
    endif()
  endforeach()
endfunction()
