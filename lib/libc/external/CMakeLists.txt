# SPDX-License-Identifier: Apache-2.0

# External C libraries, such as the host C library of native builds, may not provide the
# ISO C Annex K bounds-checking interfaces
if(CONFIG_COMMON_LIBC_STRNLEN_S)
  zephyr_system_include_directories(include)
  zephyr_library()
  zephyr_library_sources(${ZEPHYR_BASE}/lib/libc/common/source/string/strnlen_s.c)
endif()
