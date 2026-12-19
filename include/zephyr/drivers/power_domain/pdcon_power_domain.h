/* SPDX-FileCopyrightText: Copyright 2026 NXP */
/* SPDX-License-Identifier: Apache-2.0 */

/**
 * @file
 * @brief RT266x PDCON power-loss preparation query.
 */

#ifndef ZEPHYR_INCLUDE_DRIVERS_POWER_DOMAIN_PDCON_POWER_DOMAIN_H_
#define ZEPHYR_INCLUDE_DRIVERS_POWER_DOMAIN_PDCON_POWER_DOMAIN_H_

#include <stdbool.h>
#include <zephyr/device.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @defgroup pdcon_power_domain PDCON power domains
 * @ingroup subsys_pm_device
 * @{
 */

/**
 * @brief Check whether a physical domain can lose power during standby.
 *
 * Call after device suspend. The domain and its subdomains must have
 * completed their TURN_OFF notifications. A physical dependency can still
 * require the supply even when the root clock is gated.
 *
 * @param dev Physical domain device belonging to the PDCON driver.
 * @retval true All required domains are prepared for power loss.
 * @retval false Preparation is incomplete, or @p dev is NULL, unready or not
 *               a physical PDCON domain.
 */
bool pdcon_pd_is_off_ready(const struct device *dev);

/** @} */

#ifdef __cplusplus
}
#endif

#endif /* ZEPHYR_INCLUDE_DRIVERS_POWER_DOMAIN_PDCON_POWER_DOMAIN_H_ */
