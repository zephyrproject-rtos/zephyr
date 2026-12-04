/*
 * Copyright 2026 NXP
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file
 * @brief NXP i.MX Message Unit MBOX driver specific API
 */

#ifndef ZEPHYR_INCLUDE_DRIVERS_MBOX_MBOX_NXP_IMX_MU_H_
#define ZEPHYR_INCLUDE_DRIVERS_MBOX_MBOX_NXP_IMX_MU_H_

#include <zephyr/device.h>
#include <zephyr/drivers/mbox.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief Check whether the last signal sent on a channel is still pending.
 *
 * @param dev MU device instance
 * @param channel_id Channel ID
 *
 * @retval true  The remote core has not handled the previous signal yet.
 * @retval false No signal is pending, or @p channel_id is invalid.
 */
bool mbox_nxp_imx_mu_signal_pending(const struct device *dev, mbox_channel_id_t channel_id);

#ifdef __cplusplus
}
#endif

#endif /* ZEPHYR_INCLUDE_DRIVERS_MBOX_MBOX_NXP_IMX_MU_H_ */
