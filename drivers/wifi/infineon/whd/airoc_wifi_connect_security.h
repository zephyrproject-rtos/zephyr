/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef AIROC_WIFI_CONNECT_SECURITY_H
#define AIROC_WIFI_CONNECT_SECURITY_H

#include <stdbool.h>
#include <zephyr/net/wifi.h>
#include <whd_types.h>

/**
 * @brief Map a Zephyr security type to its WHD equivalent.
 *
 * Pure mapping with no WHD calls.
 *
 * @param security A wifi_security_type value.
 * @return The WHD security type, or WHD_SECURITY_UNKNOWN if unmapped.
 */
whd_security_t airoc_convert_zephyr_security_to_whd(int security);

/**
 * @brief Check whether whd_wifi_init_ap() accepts a WHD security type.
 *
 * WHD has no such grouping, so this is the driver's own allow-list.
 *
 * @param security A WHD security type.
 * @return true if the raw SoftAP path supports it.
 */
bool airoc_wifi_security_supported_for_ap(whd_security_t security);

#endif /* AIROC_WIFI_CONNECT_SECURITY_H */
