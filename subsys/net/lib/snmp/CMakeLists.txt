# SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
# SPDX-License-Identifier: Apache-2.0

zephyr_library()
zephyr_library_sources(
  snmp_ber.c
  snmp_registry.c
  snmp_varbind.c
  snmp_agent.c
  snmp_storage.c
  snmp_transport.c
  mib2_snmp.c
)
zephyr_library_sources_ifdef(CONFIG_SNMP_STORAGE_RAM snmp_storage_ram.c)
zephyr_library_sources_ifdef(CONFIG_SNMP_NOTIFICATIONS snmp_notify.c)
zephyr_library_sources_ifdef(CONFIG_SNMP_MIB2_SYSTEM mib2_system.c)
zephyr_library_sources_ifdef(CONFIG_SNMP_FRAMEWORK_MIB snmp_engine.c mib_framework.c)
zephyr_library_sources_ifdef(CONFIG_SNMP_VACM snmp_vacm.c)

zephyr_linker_sources(SECTIONS iterables_snmp.ld)
