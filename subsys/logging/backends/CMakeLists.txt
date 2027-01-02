# Copyright (c) 2026 Sentek Pty Ltd
# SPDX-License-Identifier: Apache-2.0

zephyr_sources_ifdef(
  CONFIG_LOG_BACKEND_ADSP
  log_backend_adsp.c
)

zephyr_sources_ifdef(
  CONFIG_LOG_BACKEND_ADSP_MTRACE
  log_backend_adsp_mtrace.c
)

zephyr_sources_ifdef(
  CONFIG_LOG_BACKEND_BLE
  log_backend_ble.c
)

zephyr_sources_ifdef(
  CONFIG_LOG_BACKEND_EFI_CONSOLE
  log_backend_efi_console.c
)

zephyr_sources_ifdef(
  CONFIG_LOG_BACKEND_FS
  log_backend_fs.c
)

zephyr_sources_ifdef(
  CONFIG_LOG_BACKEND_MQTT
  log_backend_mqtt.c
)

zephyr_sources_ifdef(
  CONFIG_LOG_BACKEND_NATIVE_POSIX
  log_backend_native_posix.c
)

zephyr_sources_ifdef(
  CONFIG_LOG_BACKEND_NET
  log_backend_net.c
)

zephyr_sources_ifdef(
  CONFIG_LOG_BACKEND_WS
  log_backend_ws.c
)

zephyr_sources_ifdef(
  CONFIG_LOG_BACKEND_RTT
  log_backend_rtt.c
)

zephyr_include_directories_ifdef(
  CONFIG_LOG_BACKEND_SPINEL
  ${ZEPHYR_BASE}/subsys/net/lib/openthread/platform/
)

zephyr_sources_ifdef(
  CONFIG_LOG_BACKEND_SPINEL
  log_backend_spinel.c
)

zephyr_sources_ifdef(
  CONFIG_LOG_BACKEND_SWO
  log_backend_swo.c
)

zephyr_sources_ifdef(
  CONFIG_LOG_BACKEND_UART
  log_backend_uart.c
)

zephyr_sources_ifdef(
  CONFIG_LOG_BACKEND_XTENSA_SIM
  log_backend_xtensa_sim.c
)

zephyr_sources_ifdef(
  CONFIG_LOG_MULTIDOMAIN_BACKEND
  log_multidomain_backend.c
)

zephyr_sources_ifdef(
  CONFIG_LOG_BACKEND_IPC_SERVICE
  log_backend_ipc_service.c
)

zephyr_sources_ifdef(
  CONFIG_LOG_BACKEND_SEMIHOST
  log_backend_semihost.c
)

zephyr_sources_ifdef(
  CONFIG_LOG_BACKEND_ACP
  log_backend_acp.c
)

zephyr_sources_ifdef(
  CONFIG_LOG_BACKEND_FCB
  log_backend_fcb.c
  fcb_log.c
)

zephyr_sources_ifdef(
  CONFIG_FCB_LOG_SHELL
  fcb_shell.c
  fcb_shell.h
)

if(CONFIG_LOG_BACKEND_FCB)
# Add the private fcb directory to the include path
  zephyr_library_include_directories(${ZEPHYR_BASE}/subsys/fs/fcb)
endif()

if(CONFIG_FCB_LOG_SHELL)
  zephyr_include_directories(.)
endif()
