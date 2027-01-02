/*
 * Copyright (c) 2025 Nordic Semiconductor ASA
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef ZEPHYR_INCLUDE_USBH_HOST_H
#define ZEPHYR_INCLUDE_USBH_HOST_H

#include <stdbool.h>
#include <zephyr/usb/usbh.h>

/**
 * @brief Lock the USB host stack context
 *
 * Host-wide lock for @c ctx->udevs and @c ctx->root cache maintenance.
 * Acquire before iterating or mutating the device list unless the caller
 * runs on the serialized USB bus event thread with no concurrent access.
 *
 * Lock order when multiple locks are needed:
 * 1. @c udev->mutex (per-device enumeration)
 * 2. host lock (@c ctx->mutex)
 * 3. @c ch9_req_lock (synchronous control transfers)
 *
 * Never acquire the host lock while waiting inside @c ch9_req_lock.
 *
 * @param[in] uhs_ctx Pointer to a host context
 */
static inline void usbh_host_lock(struct usbh_context *const uhs_ctx)
{
	k_mutex_lock(&uhs_ctx->mutex, K_FOREVER);
}

/**
 * @brief Unlock the USB host stack context
 *
 * @param[in] uhs_ctx Pointer to a host context
 */
static inline void usbh_host_unlock(struct usbh_context *const uhs_ctx)
{
	k_mutex_unlock(&uhs_ctx->mutex);
}

#endif /* ZEPHYR_INCLUDE_USBH_HOST_H */
