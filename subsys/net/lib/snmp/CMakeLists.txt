# SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
# SPDX-License-Identifier: Apache-2.0

zephyr_library()
zephyr_library_sources(
  snmp_ber.c
  snmp_registry.c
  snmp_varbind.c
  snmp_agent.c
  snmp_transport.c
)

zephyr_linker_sources(SECTIONS iterables_snmp.ld)
