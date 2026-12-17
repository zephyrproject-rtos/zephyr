# SPDX-License-Identifier: Apache-2.0

zephyr_system_include_directories(include)

zephyr_library()
zephyr_library_property(ALLOW_EMPTY TRUE)
zephyr_library_sources_ifdef(CONFIG_COMMON_LIBC_ABORT source/stdlib/abort.c)
zephyr_library_sources_ifdef(CONFIG_COMMON_LIBC_ASCTIME source/time/asctime.c)
zephyr_library_sources_ifdef(CONFIG_COMMON_LIBC_CTIME source/time/ctime.c)
zephyr_library_sources_ifdef(CONFIG_COMMON_LIBC_LOCALTIME_R_UTC source/time/localtime.c)
zephyr_library_sources_ifdef(CONFIG_COMMON_LIBC_TIME source/time/time.c)
zephyr_library_sources_ifdef(CONFIG_COMMON_LIBC_MALLOC source/stdlib/malloc.c)
zephyr_library_sources_ifdef(CONFIG_COMMON_LIBC_CALLOC source/stdlib/calloc.c)
zephyr_library_sources_ifdef(CONFIG_COMMON_LIBC_REALLOCARRAY source/stdlib/reallocarray.c)
zephyr_library_sources_ifdef(CONFIG_COMMON_LIBC_STRNLEN_S source/string/strnlen_s.c)
zephyr_library_sources_ifdef(CONFIG_COMMON_LIBC_THRD
    source/thrd/cnd.c
    source/thrd/mtx.c
    source/thrd/once.c
    source/thrd/thrd.c
    source/thrd/tss.c
    )
zephyr_library_sources_ifdef(CONFIG_COMMON_LIBC_REMOVE source/stdio/remove.c)

if(NOT CONFIG_ERRNO_IN_TLS AND NOT CONFIG_LIBC_ERRNO)
  zephyr_syscall_header(${ZEPHYR_BASE}/include/zephyr/sys/errno_private.h)
endif()

zephyr_library_sources(source/errno/errno.c)

# Prevent compiler from optimizing calloc into an infinite recursive call
zephyr_library_compile_options($<TARGET_PROPERTY:compiler,no_builtin_malloc>)

if(CONFIG_COMMON_LIBC_STRNLEN AND NOT CONFIG_POSIX_C_LIB_EXT)
  zephyr_library_sources(${ZEPHYR_BASE}/subsys/portability/posix/c_lib_ext/strnlen.c)
endif()

zephyr_library_include_directories(source/time)

if(CONFIG_COMMON_LIBC_ASCTIME OR CONFIG_COMMON_LIBC_CTIME OR
   (CONFIG_POSIX_C_LANG_SUPPORT_R AND NOT CONFIG_TC_PROVIDES_POSIX_C_LANG_SUPPORT_R))
  zephyr_library_sources(source/time/asctime_impl.c)
endif()

if(CONFIG_COMMON_LIBC_CTIME OR (CONFIG_POSIX_C_LANG_SUPPORT_R AND NOT CONFIG_TC_PROVIDES_POSIX_C_LANG_SUPPORT_R))
  zephyr_library_sources(source/time/ctime_impl.c)
endif()

if(CONFIG_COMMON_LIBC_GMTIME_R OR (NOT CONFIG_TC_PROVIDES_POSIX_C_LANG_SUPPORT_R AND
   (CONFIG_POSIX_C_LANG_SUPPORT_R OR CONFIG_STD_C23)))
  zephyr_library_sources(source/time/gmtime_impl.c)
endif()

if(CONFIG_COMMON_LIBC_LOCALTIME_R_UTC OR (NOT CONFIG_TC_PROVIDES_POSIX_C_LANG_SUPPORT_R AND
   (CONFIG_POSIX_C_LANG_SUPPORT_R OR CONFIG_STD_C23)))
  zephyr_library_sources(source/time/localtime_impl.c)
endif()

if(NOT CONFIG_POSIX_C_LANG_SUPPORT_R AND NOT CONFIG_TC_PROVIDES_POSIX_C_LANG_SUPPORT_R)
  zephyr_library_sources_ifdef(CONFIG_COMMON_LIBC_ASCTIME_R ${ZEPHYR_BASE}/subsys/portability/posix/c_lang_support_r/asctime_r.c)
  zephyr_library_sources_ifdef(CONFIG_COMMON_LIBC_CTIME_R ${ZEPHYR_BASE}/subsys/portability/posix/c_lang_support_r/ctime_r.c)
endif()
