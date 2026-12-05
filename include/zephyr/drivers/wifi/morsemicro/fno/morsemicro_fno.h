/*
 * Copyright 2026 Morse Micro
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file
 * @brief Morse Micro FNO Wi-Fi driver API for applications.
 * @ingroup morsemicro_fno
 */

#ifndef ZEPHYR_INCLUDE_DRIVERS_WIFI_MORSEMICRO_FNO_MORSEMICRO_FNO_H_
#define ZEPHYR_INCLUDE_DRIVERS_WIFI_MORSEMICRO_FNO_MORSEMICRO_FNO_H_

#include <mmfno.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief Morse Micro FNO Wi-Fi driver API.
 * @defgroup morsemicro_fno Morse Micro FNO Wi-Fi driver
 * @ingroup wifi_mgmt
 * @since 4.6
 * @version 0.1.0
 * @{
 */

/**
 * @brief Get the FNO controller handle for direct access to the agent.
 *
 * Applications should use the standard Zephyr Wi-Fi management and socket
 * APIs. This handle is an escape hatch for agent features those APIs do not
 * cover, through the mmfno_* API in hal_morsemicro (see mmfno.h).
 *
 * The driver sends its own commands through the same handle. Commands that
 * change state the driver tracks, such as connecting, disconnecting, or
 * opening and closing sockets, leave the driver out of step with the agent
 * and must not be sent through it.
 *
 * Commands are serialized with the driver's own, block until the agent
 * responds, and must not be sent from interrupt context. While the agent
 * restarts, they fail with an error status.
 *
 * @return Controller handle, valid for the life of the system, or NULL if
 *         the driver has not initialized or failed to initialize.
 */
struct mmfno *morsemicro_fno_get_controller(void);

/**
 * @}
 */

#ifdef __cplusplus
}
#endif

#endif /* ZEPHYR_INCLUDE_DRIVERS_WIFI_MORSEMICRO_FNO_MORSEMICRO_FNO_H_ */
