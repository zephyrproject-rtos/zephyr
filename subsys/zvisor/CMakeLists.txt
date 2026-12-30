# SPDX-FileCopyrightText: Copyright (c) 2026 Process Mission
# SPDX-License-Identifier: Apache-2.0

zephyr_library()
zephyr_library_sources(
  mmio.c
  payload.c
  vcpu.c
  vm.c
  zvisor.c
)

zephyr_linker_sources(SECTIONS iterables.ld)
zephyr_iterable_section(NAME zvisor_vm KVMA RAM_REGION GROUP RODATA_REGION)
