# SPDX-License-Identifier: Apache-2.0

cmake_minimum_required(VERSION 3.28.0)

find_package(Zephyr REQUIRED HINTS $ENV{ZEPHYR_BASE})
project(bsim_test_advx)

add_subdirectory("${ZEPHYR_BASE}/tests/bsim/babblekit" babblekit)
add_subdirectory("${ZEPHYR_BASE}/tests/bluetooth/common/testlib" testlib)
target_link_libraries(app PRIVATE
  babblekit
  testlib
)

target_sources(app PRIVATE
  "src/main.c"
  "src/aux_time.c"
  "src/scan_req_tgta.c"
  "src/anonymous.c"
  "src/connect.c"
  "src/connect_cancel.c"
  "src/test_aux_connect.c"
  "src/test_aux_connect_preempt.c"
)

zephyr_include_directories(
  ${ZEPHYR_BASE}
  ${BSIM_COMPONENTS_PATH}/libUtilv1/src/
  ${BSIM_COMPONENTS_PATH}/libPhyComv1/src/
  ${ZEPHYR_BASE}/subsys/bluetooth/controller/include
  ${ZEPHYR_BASE}/subsys/bluetooth/controller/ll_sw
  ${ZEPHYR_BASE}/subsys/bluetooth/controller/ll_sw/nordic/
  ${ZEPHYR_BASE}/subsys/bluetooth/controller/ll_sw/nordic/lll
  ${ZEPHYR_BASE}/subsys/bluetooth/controller/util
  ${ZEPHYR_BASE}/subsys/bluetooth/controller/hal
  )

# src/anonymous.c checks the Direct_Address_Type of the HCI event in its own
# bt_hci_le_adv_ext_report(), which hands the event on to the one of the Host
set_source_files_properties(${ZEPHYR_BASE}/subsys/bluetooth/host/scan.c
  DIRECTORY ${ZEPHYR_BASE}/subsys/bluetooth/host
  PROPERTIES COMPILE_DEFINITIONS bt_hci_le_adv_ext_report=real_bt_hci_le_adv_ext_report)

# src/test_aux_connect_preempt.c recognizes the AUX_CONNECT_RSP, and can change
# its TargetA, in its own radio_pkt_tx_set(), which hands the packet on to the
# one of the radio HAL
set_source_files_properties(
  ${ZEPHYR_BASE}/subsys/bluetooth/controller/ll_sw/nordic/hal/nrf5/radio/radio.c
  DIRECTORY ${ZEPHYR_BASE}/subsys/bluetooth/controller/ll_sw/nordic
  PROPERTIES COMPILE_DEFINITIONS radio_pkt_tx_set=real_radio_pkt_tx_set)

# src/test_aux_connect_preempt.c reads the LE Enhanced Connection Complete event
# of a central in its own hci_evt_encode(), which calls the one of the HCI of
# the Controller first
set_source_files_properties(
  ${ZEPHYR_BASE}/subsys/bluetooth/controller/hci/hci.c
  DIRECTORY ${ZEPHYR_BASE}/subsys/bluetooth/controller
  PROPERTIES COMPILE_DEFINITIONS hci_evt_encode=real_hci_evt_encode)
