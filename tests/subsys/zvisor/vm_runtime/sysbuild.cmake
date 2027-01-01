# SPDX-FileCopyrightText: Copyright (c) 2026 Process Mission
# SPDX-License-Identifier: Apache-2.0

include(zvisor_sysbuild)

zvisor_sysbuild_add_guest(
  APPLICATION guest_smp
  SOURCE_DIR ${APP_DIR}/guest
  BOARD zvisor_vm_arm64
  VM_IDS 0
)
zvisor_sysbuild_add_guest(
  APPLICATION guest_up
  SOURCE_DIR ${APP_DIR}/guest
  BOARD zvisor_vm_arm64
  VM_IDS 1
)
set_config_int(guest_up CONFIG_MP_MAX_NUM_CPUS 1)

if(BOARD STREQUAL "rock_5b")
  set_config_bool(guest_smp CONFIG_UART_INTERRUPT_DRIVEN y)
endif()
