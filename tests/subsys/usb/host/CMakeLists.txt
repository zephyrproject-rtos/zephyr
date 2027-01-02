# SPDX-FileCopyrightText: Copyright Nordic Semiconductor ASA
# SPDX-License-Identifier: Apache-2.0

cmake_minimum_required(VERSION 3.28.0)

find_package(Zephyr REQUIRED HINTS $ENV{ZEPHYR_BASE})
project(test_usbh)

include(${ZEPHYR_BASE}/samples/subsys/usb/common/common.cmake)

target_include_directories(app PRIVATE include)
target_include_directories(app PRIVATE ${ZEPHYR_BASE}/tests/subsys/usb/host/common)
target_include_directories(app PRIVATE ${ZEPHYR_BASE}/subsys/usb/host)
target_include_directories(app PRIVATE ${ZEPHYR_BASE}/drivers/usb/uhc)

target_sources(app PRIVATE
  src/main.c
  src/class.c
  src/desc_bounds.c
  src/hub_reset_ownership.c
  src/hub_irq_recovery.c
  src/root_disconnect_policy.c
  src/xhci_root_disconnect_timing.c
  src/xhci_bulk_unplug_quiesce.c
  src/host_core_policy.c
  src/address_state.c
  src/device_lifetime.c
  src/uhc_vrt_test_hooks.c
  src/usbh_xfer_test_evt.c
  src/xfer_lifetime.c
  src/xfer_lifetime_submit.c
  src/header_include_ch9.c
  src/header_include_ch9_hub.c
  src/header_include_hub.c
  src/header_include_hub_ch9.c
  src/xhci_in_bytes.c
  src/xhci_ep_interval.c
  src/xhci_evt_cycle.c
  src/xhci_cmd_match.c
  src/xhci_dma_align.c
  src/xhci_bulk_interior.c
  src/xhci_ctx_bounds.c
  ${ZEPHYR_BASE}/drivers/usb/uhc/xhci_bulk.c
)
