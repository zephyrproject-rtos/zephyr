# SPDX-License-Identifier: Apache-2.0

if(CONFIG_PM)
  zephyr_sources(pm.c state.c)
  zephyr_sources_ifdef(CONFIG_PM_STATS pm_stats.c)
endif()

add_subdirectory(policy)

zephyr_sources_ifdef(CONFIG_PM_DEVICE device.c)
zephyr_sources_ifdef(CONFIG_PM_DEVICE_RUNTIME device_runtime.c)
zephyr_sources_ifdef(CONFIG_PM_DEVICE_SHELL pm_shell.c)
zephyr_sources_ifdef(CONFIG_PM_CPU_SHELL pm_cpu_shell.c)
zephyr_sources_ifdef(CONFIG_PM_DEVICE_SYSTEM_MANAGED device_system_managed.c)

if(CONFIG_PM_DEVICE_SYSTEM_MANAGED_POWER_LOSS)
  zephyr_linker_sources(SECTIONS device_system_power_loss.ld)
  zephyr_iterable_section(NAME pm_device_dependency_order KVMA RAM_REGION GROUP RODATA_REGION)
  zephyr_iterable_section(NAME pm_device_domain_member KVMA RAM_REGION GROUP RODATA_REGION)
  zephyr_iterable_section(NAME pm_device_notifying_domain KVMA RAM_REGION GROUP RODATA_REGION)
endif()
