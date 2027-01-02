# SPDX-License-Identifier: Apache-2.0

zephyr_syscall_header(${ZEPHYR_BASE}/include/zephyr/drivers/fuel_gauge.h)

zephyr_library()

zephyr_library_sources_ifdef(CONFIG_USERSPACE fuel_gauge_syscall_handlers.c)

if(CONFIG_EMUL AND CONFIG_USERSPACE)
  zephyr_syscall_header(${ZEPHYR_BASE}/include/zephyr/drivers/emul_fuel_gauge.h)
  zephyr_library_sources(emul_fuel_gauge_syscall_handlers.c)
endif()

# zephyr-keep-sorted-start
add_subdirectory_ifdef(CONFIG_BQ27Z746 bq27z746)
add_subdirectory_ifdef(CONFIG_BQ40Z50 bq40z50)
add_subdirectory_ifdef(CONFIG_FUEL_GAUGE_ADP5360 adp5360)
add_subdirectory_ifdef(CONFIG_FUEL_GAUGE_AXP2101 axp2101)
add_subdirectory_ifdef(CONFIG_FUEL_GAUGE_BQ27220 bq27220)
add_subdirectory_ifdef(CONFIG_FUEL_GAUGE_COMPOSITE composite)
add_subdirectory_ifdef(CONFIG_FUEL_GAUGE_LTC2941 ltc2941)
add_subdirectory_ifdef(CONFIG_FUEL_GAUGE_LTC2959 ltc2959)
add_subdirectory_ifdef(CONFIG_FUEL_GAUGE_LTC3337 ltc3337)
add_subdirectory_ifdef(CONFIG_HY4245 hy4245)
add_subdirectory_ifdef(CONFIG_LC709203F lc709203f)
add_subdirectory_ifdef(CONFIG_MAX17048 max17048)
add_subdirectory_ifdef(CONFIG_NATIVE_LINUX_FUEL_GAUGE linux_fuel_gauge)
add_subdirectory_ifdef(CONFIG_SBS_GAUGE_NEW_API sbs_gauge)
add_subdirectory_ifdef(CONFIG_SY24561 sy24561)
# zephyr-keep-sorted-stop
