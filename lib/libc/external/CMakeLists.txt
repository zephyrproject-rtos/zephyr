# SPDX-License-Identifier: Apache-2.0

zephyr_library()
zephyr_library_property(ALLOW_EMPTY TRUE)

# External C libraries, such as the host C library of native builds, may not provide the
# ISO C Annex K bounds-checking interfaces
if(CONFIG_COMMON_LIBC_STRNLEN_S)
  zephyr_system_include_directories(include)
  zephyr_library_sources(${ZEPHYR_BASE}/lib/libc/common/source/string/strnlen_s.c)
endif()

# The common libc is not built for an external C library, so build what the
# POSIX_C_LANG_SUPPORT_R functions wrap here
if(CONFIG_POSIX_C_LANG_SUPPORT_R AND NOT CONFIG_TC_PROVIDES_POSIX_C_LANG_SUPPORT_R)
  zephyr_library_sources(
    ${ZEPHYR_BASE}/lib/libc/common/source/time/asctime_impl.c
    ${ZEPHYR_BASE}/lib/libc/common/source/time/ctime_impl.c
    ${ZEPHYR_BASE}/lib/libc/common/source/time/gmtime_impl.c
    ${ZEPHYR_BASE}/lib/libc/common/source/time/localtime_impl.c
  )
endif()
