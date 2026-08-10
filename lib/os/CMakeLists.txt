# SPDX-License-Identifier: Apache-2.0

zephyr_syscall_header(
  ${ZEPHYR_BASE}/include/zephyr/sys/clock.h
  ${ZEPHYR_BASE}/include/zephyr/sys/mutex.h
)

zephyr_sources(
  boot_banner.c
  cbprintf_packaged.c
  clock.c
  printk.c
  )

if(CONFIG_SIGNAL AND NOT CONFIG_USERSPACE)
  # the futex form of sys_sem, and its interruptible take, live in kernel/userspace/sem.c
  zephyr_sources(sem.c)
endif()

if(CONFIG_ZVFS)
  if(CONFIG_ZVFS_EVENTFD)
    if(CONFIG_ZVFS_EVENTFD_IGNORE_MIN)
      set(final_eventfd_size ${CONFIG_ZVFS_EVENTFD_MAX})
    else()
      # Import all custom ZVFS_EVENTFD_ size requirements
      import_kconfig(CONFIG_ZVFS_EVENTFD_ADD_SIZE_ ${DOTCONFIG} eventfd_add_size_keys)

      # Calculate the sum of all "ADD_SIZE" requirements
      set(eventfd_add_size_sum 0)
      foreach(add_size ${eventfd_add_size_keys})
        math(EXPR eventfd_add_size_sum "${eventfd_add_size_sum} + ${${add_size}}")
      endforeach()

      if(CONFIG_ZVFS_EVENTFD_MAX LESS "${eventfd_add_size_sum}")
        # Only warn if default value 1 has been modified
        if(NOT CONFIG_ZVFS_EVENTFD_MAX EQUAL 1)
          message(WARNING "
            CONFIG_ZVFS_EVENTFD_MAX is less than requested minimum:
              ${CONFIG_ZVFS_EVENTFD_MAX} < ${eventfd_add_size_sum}
            Setting the eventfd count to ${eventfd_add_size_sum}")
        endif()

        set(final_eventfd_size ${eventfd_add_size_sum})
      else()
        # CONFIG_ZVFS_EVENTFD_MAX was greater than the sum of the requirements
        set(final_eventfd_size ${CONFIG_ZVFS_EVENTFD_MAX})
      endif()
    endif()

    zephyr_compile_definitions(ZVFS_EVENTFD_SIZE=${final_eventfd_size})
  endif()

  if(CONFIG_ZVFS_OPEN_IGNORE_MIN)
    set(final_fd_size ${CONFIG_ZVFS_OPEN_MAX})
  else()
    # Import all custom ZVFS_OPEN_ size requirements
    import_kconfig(CONFIG_ZVFS_OPEN_ADD_SIZE_ ${DOTCONFIG} add_size_keys)

    # Calculate the sum of all "ADD_SIZE" requirements
    set(add_size_sum 0)
    foreach(add_size ${add_size_keys})
      math(EXPR add_size_sum "${add_size_sum} + ${${add_size}}")
    endforeach()

    # Each eventfd also consumes a file descriptor, so reserve space in the file
    # descriptor table for the actual (possibly additive) eventfd count.
    if(CONFIG_ZVFS_EVENTFD)
      math(EXPR add_size_sum "${add_size_sum} + ${final_eventfd_size}")
    endif()

    if(CONFIG_ZVFS_OPEN_MAX LESS "${add_size_sum}")
      # Only warn if default value 0 has been modified
      if(NOT CONFIG_ZVFS_OPEN_MAX EQUAL 0)
        message(WARNING "
          CONFIG_ZVFS_OPEN_MAX is less than requested minimum:
            ${CONFIG_ZVFS_OPEN_MAX} < ${add_size_sum}
          Setting the file descriptor size to ${add_size_sum}")
      endif()

      set(final_fd_size ${add_size_sum})
    else()
      # CONFIG_ZVFS_OPEN_MAX was greater than the sum of the requirements
      set(final_fd_size ${CONFIG_ZVFS_OPEN_MAX})
    endif()
  endif()

  zephyr_compile_definitions(ZVFS_OPEN_SIZE=${final_fd_size})
endif()

zephyr_sources_ifdef(CONFIG_CBPRINTF_COMPLETE cbprintf_complete.c)
zephyr_sources_ifndef(CONFIG_64BIT div64.c)
if(NOT CONFIG_64BIT AND NOT CONFIG_SPEED_OPTIMIZATIONS AND
   (CONFIG_TIMER_READS_ITS_FREQUENCY_AT_RUNTIME OR
    CONFIG_SYSTEM_CLOCK_HW_CYCLES_PER_SEC_RUNTIME_UPDATE))
  zephyr_sources(time_units.c)
endif()
zephyr_sources_ifdef(CONFIG_CBPRINTF_NANO cbprintf_nano.c)
add_subdirectory_ifdef(CONFIG_CPU_LOAD cpu_load)

if(NOT CONFIG_PICOLIBC)
  zephyr_sources(cbprintf.c)
endif()

zephyr_sources_ifdef(CONFIG_MPSC_PBUF mpsc_pbuf.c)

zephyr_sources_ifdef(CONFIG_SPSC_PBUF spsc_pbuf.c)

zephyr_sources_ifdef(CONFIG_SCHED_DEADLINE p4wq.c)

zephyr_sources_ifdef(CONFIG_REBOOT reboot.c)

zephyr_sources_ifdef(CONFIG_POWEROFF poweroff.c)

zephyr_library_include_directories(
  ${ZEPHYR_BASE}/kernel/include
  ${ZEPHYR_BASE}/arch/${ARCH}/include
)

add_subdirectory_ifdef(CONFIG_ZVFS zvfs)

zephyr_syscall_header_ifdef(CONFIG_ZVFS_FDTABLE
  ${ZEPHYR_BASE}/include/zephyr/sys/zvfs.h
  ${ZEPHYR_BASE}/include/zephyr/sys/fdtable.h
)
zephyr_syscall_header_ifdef(CONFIG_ZVFS_SHM ${ZEPHYR_BASE}/include/zephyr/zvfs/shm.h)
zephyr_syscall_header_ifdef(CONFIG_ZVFS_FS ${ZEPHYR_BASE}/include/zephyr/sys/zvfs_fs.h)

zephyr_sources_ifdef(CONFIG_BOOTARGS boot_args.c)
zephyr_sources_ifdef(CONFIG_BOOT_FDT boot_fdt.c)

zephyr_syscall_header_ifdef(
  CONFIG_ATOMIC_OPERATIONS_C
  ${ZEPHYR_BASE}/include/zephyr/sys/atomic_c.h
)

zephyr_sources_ifdef(CONFIG_ATOMIC_OPERATIONS_C atomic_c.c)

zephyr_sources_ifdef(CONFIG_SYS_THREAD thread.c)
zephyr_sources_ifdef(CONFIG_SYS_PROCESS process.c)
zephyr_syscall_header_ifdef(CONFIG_SYS_PROCESS ${ZEPHYR_BASE}/include/zephyr/sys/process.h)
if(CONFIG_SYS_PROCESS)
  # Sum CONFIG_SYS_PROCESS_MIN with any CONFIG_SYS_PROCESS_MIN_ADD_* additions:
  # the accumulated minimum is the statically guaranteed record count.
  import_kconfig(CONFIG_SYS_PROCESS_MIN_ADD_ ${DOTCONFIG} _sys_process_min_add_keys)
  set(_sys_process_min ${CONFIG_SYS_PROCESS_MIN})
  foreach(_add ${_sys_process_min_add_keys})
    math(EXPR _sys_process_min "${_sys_process_min} + ${${_add}}")
  endforeach()
  zephyr_compile_definitions(SYS_PROCESS_MIN=${_sys_process_min})
endif()
if(CONFIG_SYS_THREAD OR CONFIG_SYS_PROCESS)
  # the clone dispatch: thread tier here, process tiers from process.c
  zephyr_sources(clone.c)
endif()
if(CONFIG_SYS_THREAD OR CONFIG_SYS_PROCESS)
  zephyr_syscall_header(${ZEPHYR_BASE}/include/zephyr/sys/thread.h)
endif()

if(CONFIG_SYS_THREAD)
  foreach(_pool STACK THREAD)
    # Sum CONFIG_SYS_THREAD_${_pool}_MIN with any CONFIG_SYS_THREAD_${_pool}_MIN_ADD_* additions
    import_kconfig(CONFIG_SYS_THREAD_${_pool}_MIN_ADD_ ${DOTCONFIG} _sys_thread_${_pool}_min_add_keys)
    set(_sys_thread_${_pool}_min ${CONFIG_SYS_THREAD_${_pool}_MIN})
    foreach(_add ${_sys_thread_${_pool}_min_add_keys})
      math(EXPR _sys_thread_${_pool}_min "${_sys_thread_${_pool}_min} + ${${_add}}")
    endforeach()
    zephyr_compile_definitions(SYS_THREAD_${_pool}_MIN=${_sys_thread_${_pool}_min})
  endforeach()
endif()

zephyr_sources_ifdef(CONFIG_SYS_TIMER sys_timer.c)
zephyr_syscall_header_ifdef(CONFIG_SYS_TIMER ${ZEPHYR_BASE}/include/zephyr/sys/timer.h)

if(CONFIG_SYS_TIMER)
  # Sum CONFIG_SYS_TIMER_MIN with any CONFIG_SYS_TIMER_MIN_ADD_* additions
  import_kconfig(CONFIG_SYS_TIMER_MIN_ADD_ ${DOTCONFIG} _sys_timer_min_add_keys)
  set(_sys_timer_min ${CONFIG_SYS_TIMER_MIN})
  foreach(_add ${_sys_timer_min_add_keys})
    math(EXPR _sys_timer_min "${_sys_timer_min} + ${${_add}}")
  endforeach()
  zephyr_compile_definitions(SYS_TIMER_MIN=${_sys_timer_min})
endif()
