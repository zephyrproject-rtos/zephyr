# SPDX-FileCopyrightText: Copyright 2020 Broadcom
# SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
# SPDX-License-Identifier: Apache-2.0

zephyr_library()

zephyr_library_sources(pcie_ep_common.c)

zephyr_library_sources_ifdef(
  CONFIG_PCIE_EP_IPROC
  pcie_ep_iproc.c
  pcie_ep_iproc_msi.c
  )

zephyr_library_sources_ifdef(CONFIG_PCIE_EPC
  pcie_epc.c
  pcie_epc_mem.c
  pcie_epf.c
)

zephyr_library_sources_ifdef(CONFIG_PCIE_EPC_LITEPCIE pcie_epc_litepcie.c)
zephyr_library_sources_ifdef(CONFIG_PCIE_EPC_QEMU pcie_epc_qemu.c)
