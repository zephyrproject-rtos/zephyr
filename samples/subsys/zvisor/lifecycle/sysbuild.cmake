# SPDX-FileCopyrightText: Copyright (c) 2026 Process Mission
# SPDX-License-Identifier: Apache-2.0

include(zvisor_sysbuild)

zvisor_sysbuild_add_guest(
  APPLICATION guest0
  SOURCE_DIR ${APP_DIR}/guest
  BOARD zvisor_vm_arm64
  VM_IDS 0
)

zvisor_sysbuild_add_guest(
  APPLICATION guest1
  SOURCE_DIR ${APP_DIR}/guest
  BOARD zvisor_vm_arm64
  VM_IDS 1
)
