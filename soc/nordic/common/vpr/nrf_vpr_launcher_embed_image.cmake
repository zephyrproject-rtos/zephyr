# Copyright (c) 2026 Nordic Semiconductor ASA
# SPDX-License-Identifier: Apache-2.0

# Image configuration script of the launcher image, see nrf_vpr_launcher_embed_image().
#
# It is included by ExternalZephyrProject_Cmake() right before the launcher image is configured,
# i.e. after the VPR images have been configured, so their Kconfig is known.

# A function is used, since ExternalProject_Get_Property() would overwrite BINARY_DIR of the
# launcher image in the scope of ExternalZephyrProject_Cmake().
function(nrf_vpr_launcher_configure launcher)
  get_target_property(vpr_images ${launcher} NRF_VPR_IMAGES)
  if(NOT vpr_images)
    set(vpr_images)
  endif()

  set(sources_var ${launcher}_NRF_VPR_IMAGE_SOURCES)
  set(sources)

  foreach(vpr ${vpr_images})
    get_target_property(vpr_embedded ${vpr} CONFIG_SOC_NRF_VPR_CODE_C_ARRAY)
    if(vpr_embedded)
      ExternalProject_Get_Property(${vpr} BINARY_DIR)
      list(APPEND sources ${BINARY_DIR}/zephyr/include/generated/bin/image.c)

      # The code is stored in the launcher image, there is nothing to flash for the VPR image.
      set_property(TARGET ${vpr} PROPERTY BUILD_ONLY TRUE)
    endif()
  endforeach()

  if(sources)
    set(${sources_var} ${sources}
        CACHE INTERNAL "VPR image code compiled into ${launcher}" FORCE)
  else()
    unset(${sources_var} CACHE)
  endif()

  # The sysbuild cache of the launcher image was created before this script was included.
  sysbuild_cache(CREATE APPLICATION ${launcher})
endfunction()

nrf_vpr_launcher_configure(${ZCMAKE_APPLICATION})
