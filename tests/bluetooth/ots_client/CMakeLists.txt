# SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
# SPDX-License-Identifier: Apache-2.0

cmake_minimum_required(VERSION 3.28.0)

find_package(Zephyr REQUIRED HINTS $ENV{ZEPHYR_BASE})
project(bluetooth_ots_client)

target_include_directories(app PRIVATE
  ${ZEPHYR_BASE}/subsys/bluetooth/services/ots
)

target_sources(app PRIVATE
  src/main.c

  ${ZEPHYR_BASE}/subsys/bluetooth/services/ots/ots_client.c
  ${ZEPHYR_BASE}/subsys/bluetooth/host/uuid.c
  ${ZEPHYR_BASE}/lib/uuid/uuid.c
)

target_compile_options(app PRIVATE
  -DCONFIG_BT_BUF_ACL_RX_SIZE=69
  -DCONFIG_BT_BUF_ACL_TX_COUNT=5
  -DCONFIG_BT_BUF_EVT_RX_COUNT=10
  -DCONFIG_BT_MAX_CONN=1
  -DCONFIG_BT_OTS_CLIENT=1
  -DCONFIG_BT_OTS_CLIENT_LOG_LEVEL=2
  -DCONFIG_BT_OTS_L2CAP_CHAN_TX_MTU=256
  -DCONFIG_BT_OTS_MAX_OBJ_CNT=5
  -DCONFIG_BT_OTS_OBJ_MAX_NAME_LEN=120
)
