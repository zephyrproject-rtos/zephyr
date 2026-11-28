# Copyright (c) 2024 Nordic Semiconductor
#
# SPDX-License-Identifier: Apache-2.0

# This sysbuild CMake file sets the sysbuild controlled settings as properties
# on all images.

if(SB_CONFIG_COMPILER_WARNINGS_AS_ERRORS)
  set_config_bool(${ZCMAKE_APPLICATION} CONFIG_COMPILER_WARNINGS_AS_ERRORS y)
endif()
if(SB_CONFIG_DEPRECATED_KCONFIGS_AS_ERRORS)
  set_config_bool(${ZCMAKE_APPLICATION} CONFIG_DEPRECATED_KCONFIGS_AS_ERRORS y)
endif()

if(NOT SB_CONFIG_FLASH_LOADER_NONE)
  set_config_bool(${ZCMAKE_APPLICATION} CONFIG_BOARD_HAS_FLASH_LOADER y)
endif()
