# SPDX-FileCopyrightText: Copyright (c) 2026 Infineon Technologies AG,
# SPDX-FileCopyrightText: or an affiliate of Infineon Technologies AG. All rights reserved.
# SPDX-License-Identifier: Apache-2.0

zephyr_library_sources(
  airoc.c
  airoc_boot.c
  airoc_mgmt.c
)
zephyr_library_sources_ifdef(CONFIG_AIROC_WIFI_BUS_SDIO airoc_sdio.c)
zephyr_library_sources_ifdef(CONFIG_AIROC_WIFI_BUS_SPI airoc_gspi.c)
zephyr_library_sources_ifdef(CONFIG_WIFI_AIROC_HOST_SCAN_CACHE airoc_cache.c)

# Firmware and regulatory (CLM) blobs and the NVRAM text of the board's module
# come from the Infineon HAL module.
set(blobs "${ZEPHYR_HAL_INFINEON_MODULE_DIR}/zephyr/blobs/img/whd/resources")
set(nvram_base "${ZEPHYR_HAL_INFINEON_MODULE_DIR}/whd-expansion/WHD")

if(CONFIG_CYW55500)
  set(fw "${blobs}/firmware/COMPONENT_55500/COMPONENT_SM/55500A1.trxcse")
  set(clm "${blobs}/clm/COMPONENT_55500")
  set(clm_name "55500A1.clm_blob")
  set(nvram "${nvram_base}/COMPONENT_WIFI6/resources/nvram/COMPONENT_55500")
  if(CONFIG_CYW955513SDM2WLIPA_SM)
    set(clm_dir "CYW955513SDM2WLIPA")
    set(nvram_file "COMPONENT_CYW955513SDM2WLIPA/cyw955513sdm2wlipa.txt")
  elseif(CONFIG_CYW55513IUBG_SM)
    set(clm_dir "CYW55513IUBG")
    set(nvram_file "COMPONENT_CYW55513IUBG/cyw955513wlipa_rev103.txt")
  elseif(CONFIG_CYW55513_MURATA_2FY_SM)
    set(clm_dir "CYW55513IUBG")
    set(nvram_file "COMPONENT_MURATA-2FY/cyw55500-sdio-mur-2FY.txt")
  else()
    set(clm_dir "CYW55513_MOD_PSE84_SOM")
    set(nvram_file "COMPONENT_CYW55513_MOD_PSE84_SOM/cyw55513modpse84som_rev3.txt")
  endif()
elseif(CONFIG_CYW4343W)
  set(fw "${blobs}/firmware/COMPONENT_4343W/4343WA1.bin")
  set(clm "${blobs}/clm/COMPONENT_4343W")
  set(clm_name "4343WA1.clm_blob")
  set(nvram "${nvram_base}/COMPONENT_WIFI5/resources/nvram/COMPONENT_4343W")
  set(clm_dir "MURATA-1DX")
  set(nvram_file "COMPONENT_MURATA-1DX/cyw94343cy8cmod.txt")
else()
  set(fw "${blobs}/firmware/COMPONENT_43439/43439A0.bin")
  set(clm "${blobs}/clm/COMPONENT_43439")
  set(clm_name "43439A0.clm_blob")
  set(nvram "${nvram_base}/COMPONENT_WIFI5/resources/nvram/COMPONENT_43439")
  if(CONFIG_CYW43439_STERLING_LWBPLUS)
    set(clm_dir "STERLING-LWBplus")
  else()
    set(clm_dir "MURATA-1YN")
  endif()
  set(nvram_file "COMPONENT_${clm_dir}/cyfmac43439-1YN.txt")
endif()
set(clm "${clm}/COMPONENT_${clm_dir}/${clm_name}")

set(gen_dir "${CMAKE_CURRENT_BINARY_DIR}/generated")
zephyr_library_include_directories("${gen_dir}")
if(CONFIG_BUILD_ONLY_NO_BLOBS)
  # Compile-only builds get empty firmware and CLM images, and a driver that
  # does not start.
  foreach(inc airoc_fw.inc airoc_clm.inc)
    file(WRITE "${gen_dir}/${inc}" "")
  endforeach()
else()
  zephyr_blobs_verify(FILES "${fw}" "${clm}" REQUIRED)
  generate_inc_file_for_target("${ZEPHYR_CURRENT_LIBRARY}" "${fw}" "${gen_dir}/airoc_fw.inc")
  generate_inc_file_for_target("${ZEPHYR_CURRENT_LIBRARY}" "${clm}" "${gen_dir}/airoc_clm.inc")
endif()

# The NVRAM text is source, not a blob, so every build packs it. The firmware
# takes it as zero-ended entries padded to whole words.
add_custom_command(
  OUTPUT "${gen_dir}/airoc_nvram.bin"
  COMMAND "${PYTHON_EXECUTABLE}" "${ZEPHYR_BASE}/scripts/build/kv2bin.py"
          --file "${nvram}/${nvram_file}" --output "${gen_dir}/airoc_nvram.bin" --align 4
  DEPENDS "${nvram}/${nvram_file}" "${ZEPHYR_BASE}/scripts/build/kv2bin.py"
)
generate_inc_file_for_target("${ZEPHYR_CURRENT_LIBRARY}" "${gen_dir}/airoc_nvram.bin"
                             "${gen_dir}/airoc_nvram.inc")
