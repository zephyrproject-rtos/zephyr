# SPDX-License-Identifier: Apache-2.0

# The old board targets still resolve to CA7, but their application files
# are no longer selected automatically.
function(pico_ultra_check_legacy_files extension base_dir)
  set(selected_files ${ARGN})
  zephyr_list(TRANSFORM selected_files NORMALIZE_PATHS)
  set(selected_paths)
  foreach(path IN LISTS selected_files)
    file(REAL_PATH "${path}" absolute_path BASE_DIRECTORY "${base_dir}")
    list(APPEND selected_paths "${absolute_path}")
  endforeach()

  foreach(name pico_ultra pico_ultra_rv1106)
    set(legacy_file "${APPLICATION_CONFIG_DIR}/boards/${name}.${extension}")
    if(EXISTS "${legacy_file}")
      file(REAL_PATH "${legacy_file}" legacy_path)
      if(NOT legacy_path IN_LIST selected_paths)
        message(WARNING
          "boards/${name}.${extension} is not loaded for pico_ultra/rv1106/ca7. "
          "Rename it to boards/pico_ultra_ca7.${extension} for automatic selection."
        )
      endif()
    endif()
  endforeach()
endfunction()

if(BOARD_QUALIFIERS STREQUAL "rv1106/ca7")
  pico_ultra_check_legacy_files(overlay "${APPLICATION_SOURCE_DIR}"
                                ${DTC_OVERLAY_FILE} ${EXTRA_DTC_OVERLAY_FILE})
  pico_ultra_check_legacy_files(conf "${APPLICATION_CONFIG_DIR}"
                                ${CONF_FILE} ${EXTRA_CONF_FILE})
endif()
