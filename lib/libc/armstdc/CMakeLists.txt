# SPDX-License-Identifier: Apache-2.0

zephyr_library()
zephyr_library_sources(src/errno.c)
zephyr_library_sources(src/libc-hooks.c)
zephyr_library_sources_ifndef(CONFIG_MULTITHREADING src/threading_weak.c)

zephyr_system_include_directories(include)

if(CONFIG_STD_C23)
  zephyr_library_include_directories(${ZEPHYR_BASE}/lib/libc/common/source/time)
  zephyr_library_sources(${ZEPHYR_BASE}/subsys/portability/posix/c_lang_support_r/gmtime_r.c)
  zephyr_library_sources(${ZEPHYR_BASE}/subsys/portability/posix/c_lang_support_r/localtime_r.c)
endif()
