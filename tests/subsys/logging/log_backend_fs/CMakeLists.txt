# SPDX-License-Identifier: Apache-2.0

cmake_minimum_required(VERSION 3.28.0)
find_package(Zephyr REQUIRED HINTS $ENV{ZEPHYR_BASE})
project(log_backend_fs_test)

if(CONFIG_TEST_LOG_BACKEND_FS_STARTUP)
  set(app_sources src/log_fs_startup_test.c)
else()
  set(app_sources src/log_fs_test.c)
endif()
target_sources(app PRIVATE
  ${ZEPHYR_BASE}/subsys/logging/backends/log_backend_fs.c
  ${app_sources}
)

target_compile_definitions(app PRIVATE
  CONFIG_LOG_BACKEND_FS_OUTPUT_DEFAULT=0
  CONFIG_LOG_BACKEND_FS_FILE_PREFIX="log."
  CONFIG_LOG_BACKEND_FS_DIR="/lfs1"
  CONFIG_LOG_BACKEND_FS_FILE_SIZE=128
  CONFIG_LOG_BACKEND_FS_FILES_LIMIT=4
  CONFIG_LOG_BACKEND_FS_OVERWRITE=1
  CONFIG_LOG_BACKEND_FS_APPEND_TO_NEWEST_FILE=1
)
