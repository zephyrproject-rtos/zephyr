# Copyright The Zephyr Project Contributors
# SPDX-License-Identifier: Apache-2.0

set(POSIX_VERSION 200809L)

if(CONFIG_POSIX_C_LANG_SUPPORT_R)
  zephyr_compile_definitions(_POSIX_THREAD_SAFE_FUNCTIONS=${POSIX_VERSION})
endif()

if(NOT CONFIG_TC_PROVIDES_POSIX_C_LANG_SUPPORT_R)
  zephyr_library()
  zephyr_library_include_directories(${ZEPHYR_BASE}/lib/libc/common/source/time)
  zephyr_library_sources(
    asctime_r.c
    ctime_r.c
  )
  if(NOT CONFIG_STD_C23)
    zephyr_library_sources(
      gmtime_r.c
      localtime_r.c
    )
  endif()
endif()
