# Copyright (c) 2026 Dhruv Menon <dhruvmenon1104@gmail.com>
# SPDX-License-Identifier: Apache-2.0

# Included from the parent directory, so that the generated policy source
# below is in the directory scope of the llext library.
set(llext_auth_dir ${CMAKE_CURRENT_LIST_DIR})

zephyr_library_sources(
  ${llext_auth_dir}/auth.c
  ${llext_auth_dir}/event.c
  ${llext_auth_dir}/image.c
  ${llext_auth_dir}/loader.c
  ${llext_auth_dir}/policy.c
)
zephyr_library_sources_ifdef(CONFIG_LLEXT_AUTH_FLOOR ${llext_auth_dir}/floor.c)
zephyr_library_sources_ifdef(CONFIG_LLEXT_AUTH_SHELL ${llext_auth_dir}/shell.c)
zephyr_library_include_directories(${llext_auth_dir})

if(NOT CONFIG_LLEXT_AUTH_POLICY_FILE)
  message(FATAL_ERROR "CONFIG_LLEXT_AUTH needs CONFIG_LLEXT_AUTH_POLICY_FILE")
endif()

cmake_path(ABSOLUTE_PATH CONFIG_LLEXT_AUTH_POLICY_FILE BASE_DIRECTORY ${APPLICATION_SOURCE_DIR}
  OUTPUT_VARIABLE llext_auth_policy
)
set(llext_auth_policy_c ${CMAKE_CURRENT_BINARY_DIR}/llext_auth_policy.c)

add_custom_command(
  OUTPUT ${llext_auth_policy_c}
  COMMAND ${PYTHON_EXECUTABLE} ${ZEPHYR_BASE}/scripts/build/gen_llext_auth_policy.py
    --policy ${llext_auth_policy}
    --config ${DOTCONFIG}
    --mcuboot-dir "${ZEPHYR_MCUBOOT_MODULE_DIR}"
    --output ${llext_auth_policy_c}
    --depfile ${llext_auth_policy_c}.d
  DEPFILE ${llext_auth_policy_c}.d
  DEPENDS
    ${llext_auth_policy}
    ${DOTCONFIG}
    ${ZEPHYR_BASE}/scripts/build/gen_llext_auth_policy.py
  COMMENT "Generating LLEXT authentication policy"
)
zephyr_library_sources(${llext_auth_policy_c})
