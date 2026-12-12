/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

#include <string.h>

#include <zephyr/device.h>
#include <zephyr/init.h>
#include "uhc_common.h"
#include "uhc_api_mock.h"

struct uhc_api_mock_priv {
	struct uhc_api_mock_stats stats;
};

static struct uhc_api_mock_priv *mock_priv(const struct device *dev)
{
	struct uhc_data *data = dev->data;

	return data->priv;
}

static void mock_record_call(const struct device *dev, enum uhc_api_mock_hook_id hook)
{
	struct uhc_api_mock_priv *priv = mock_priv(dev);
	struct uhc_api_mock_stats *st = &priv->stats;

	if (st->call_order_count < UHC_API_MOCK_MAX_CALL_ORDER) {
		st->call_order[st->call_order_count++] = hook;
	}
}

struct uhc_api_mock_stats *uhc_api_mock_stats_get(const struct device *dev)
{
	struct uhc_api_mock_priv *priv = mock_priv(dev);

	return &priv->stats;
}

void uhc_api_mock_stats_reset(const struct device *dev)
{
	struct uhc_api_mock_priv *priv = mock_priv(dev);

	memset(&priv->stats, 0, sizeof(priv->stats));
}

static int mock_lock(const struct device *dev)
{
	return uhc_lock_internal(dev, K_FOREVER);
}

static int mock_unlock(const struct device *dev)
{
	return uhc_unlock_internal(dev);
}

static int mock_init(const struct device *dev)
{
	struct uhc_data *data = dev->data;

	k_mutex_init(&data->mutex);

	return 0;
}

static int mock_enable(const struct device *dev)
{
	ARG_UNUSED(dev);

	return 0;
}

static int mock_disable(const struct device *dev)
{
	ARG_UNUSED(dev);

	return 0;
}

static int mock_shutdown(const struct device *dev)
{
	struct uhc_data *data = dev->data;

	atomic_clear_bit(&data->status, UHC_STATUS_INITIALIZED);
	atomic_clear_bit(&data->status, UHC_STATUS_ENABLED);

	return 0;
}

static int mock_bus_reset(const struct device *dev)
{
	struct uhc_api_mock_priv *priv = mock_priv(dev);
	struct uhc_api_mock_stats *st = &priv->stats;

	st->bus_reset_calls++;
	mock_record_call(dev, UHC_API_MOCK_HOOK_BUS_RESET);

	return st->bus_reset_ret;
}

static int mock_root_port_reset(const struct device *dev, struct usb_device *udev)
{
	struct uhc_api_mock_priv *priv = mock_priv(dev);
	struct uhc_api_mock_stats *st = &priv->stats;

	ARG_UNUSED(udev);

	st->root_port_reset_calls++;
	mock_record_call(dev, UHC_API_MOCK_HOOK_ROOT_PORT_RESET);

	return st->root_port_reset_ret;
}

static int mock_device_prepare(const struct device *dev, struct usb_device *udev)
{
	struct uhc_api_mock_priv *priv = mock_priv(dev);
	struct uhc_api_mock_stats *st = &priv->stats;

	ARG_UNUSED(udev);

	st->device_prepare_calls++;
	mock_record_call(dev, UHC_API_MOCK_HOOK_DEVICE_PREPARE);

	return st->device_prepare_ret;
}

static int mock_device_alloc(const struct device *dev, struct usb_device *udev)
{
	struct uhc_api_mock_priv *priv = mock_priv(dev);
	struct uhc_api_mock_stats *st = &priv->stats;

	ARG_UNUSED(udev);

	st->device_alloc_calls++;
	mock_record_call(dev, UHC_API_MOCK_HOOK_DEVICE_ALLOC);

	return st->device_alloc_ret;
}

static int mock_device_address(const struct device *dev, struct usb_device *udev,
			       uint8_t *assigned_addr)
{
	struct uhc_api_mock_priv *priv = mock_priv(dev);
	struct uhc_api_mock_stats *st = &priv->stats;

	ARG_UNUSED(udev);

	st->device_address_calls++;
	mock_record_call(dev, UHC_API_MOCK_HOOK_DEVICE_ADDRESS);

	if (st->device_address_ret == 0 && assigned_addr != NULL) {
		*assigned_addr = st->assigned_addr;
	}

	return st->device_address_ret;
}

static int mock_device_free(const struct device *dev, struct usb_device *udev)
{
	struct uhc_api_mock_priv *priv = mock_priv(dev);
	struct uhc_api_mock_stats *st = &priv->stats;

	ARG_UNUSED(udev);

	st->device_free_calls++;
	mock_record_call(dev, UHC_API_MOCK_HOOK_DEVICE_FREE);

	return st->device_free_ret;
}

static int mock_endpoints_commit(const struct device *dev, struct usb_device *udev)
{
	struct uhc_api_mock_priv *priv = mock_priv(dev);
	struct uhc_api_mock_stats *st = &priv->stats;

	ARG_UNUSED(udev);

	st->endpoints_commit_calls++;
	mock_record_call(dev, UHC_API_MOCK_HOOK_ENDPOINTS_COMMIT);

	return st->endpoints_commit_ret;
}

static int mock_endpoint_recover(const struct device *dev, struct usb_device *udev, uint8_t ep,
				 enum uhc_ep_recovery_reason reason)
{
	struct uhc_api_mock_priv *priv = mock_priv(dev);
	struct uhc_api_mock_stats *st = &priv->stats;

	ARG_UNUSED(udev);

	st->endpoint_recover_calls++;
	st->last_recover_ep = ep;
	st->last_recover_reason = reason;
	mock_record_call(dev, UHC_API_MOCK_HOOK_ENDPOINT_RECOVER);

	return st->endpoint_recover_ret;
}

static int mock_ep_enqueue(const struct device *dev, struct uhc_transfer *const xfer)
{
	ARG_UNUSED(dev);

	return uhc_xfer_append(dev, xfer);
}

static int mock_ep_dequeue(const struct device *dev, struct uhc_transfer *const xfer)
{
	ARG_UNUSED(dev);
	ARG_UNUSED(xfer);

	return -ENOENT;
}

#define MOCK_API_FULL()                                                                            \
	.lock = mock_lock, .unlock = mock_unlock, .init = mock_init, .enable = mock_enable,        \
	.disable = mock_disable, .shutdown = mock_shutdown, .bus_reset = mock_bus_reset,           \
	.sof_enable = mock_enable, .bus_suspend = mock_disable, .bus_resume = mock_enable,         \
	.ep_enqueue = mock_ep_enqueue, .ep_dequeue = mock_ep_dequeue,                              \
	.endpoints_commit = mock_endpoints_commit, .endpoint_recover = mock_endpoint_recover,      \
	.device_alloc = mock_device_alloc, .device_address = mock_device_address,                  \
	.device_free = mock_device_free, .root_port_reset = mock_root_port_reset,                  \
	.device_prepare = mock_device_prepare

#define MOCK_API_BUS_ONLY()                                                                        \
	.lock = mock_lock, .unlock = mock_unlock, .init = mock_init, .enable = mock_enable,        \
	.disable = mock_disable, .shutdown = mock_shutdown, .bus_reset = mock_bus_reset,           \
	.sof_enable = mock_enable, .bus_suspend = mock_disable, .bus_resume = mock_enable,         \
	.ep_enqueue = mock_ep_enqueue, .ep_dequeue = mock_ep_dequeue,                              \
	.endpoints_commit = mock_endpoints_commit, .endpoint_recover = mock_endpoint_recover,      \
	.device_alloc = mock_device_alloc, .device_address = mock_device_address,                  \
	.device_free = mock_device_free

static DEVICE_API(uhc, uhc_api_mock_api_full) = {MOCK_API_FULL()};

static DEVICE_API(uhc, uhc_api_mock_api_bus_only) = {MOCK_API_BUS_ONLY()};

static DEVICE_API(uhc, uhc_api_mock_api_reset_only) = {
	MOCK_API_BUS_ONLY(),
	.root_port_reset = mock_root_port_reset,
};

static DEVICE_API(uhc, uhc_api_mock_api_prepare_only) = {
	MOCK_API_BUS_ONLY(),
	.device_prepare = mock_device_prepare,
};

static DEVICE_API(uhc, uhc_api_mock_api_no_bus) = {
	.lock = mock_lock,
	.unlock = mock_unlock,
	.init = mock_init,
	.enable = mock_enable,
	.disable = mock_disable,
	.shutdown = mock_shutdown,
	.sof_enable = mock_enable,
	.bus_suspend = mock_disable,
	.bus_resume = mock_enable,
	.ep_enqueue = mock_ep_enqueue,
	.ep_dequeue = mock_ep_dequeue,
	.endpoints_commit = mock_endpoints_commit,
	.endpoint_recover = mock_endpoint_recover,
	.device_alloc = mock_device_alloc,
	.device_address = mock_device_address,
	.device_free = mock_device_free,
};

#define _MOCK_API_PTR_0 &uhc_api_mock_api_full
#define _MOCK_API_PTR_1 &uhc_api_mock_api_bus_only
#define _MOCK_API_PTR_2 &uhc_api_mock_api_reset_only
#define _MOCK_API_PTR_3 &uhc_api_mock_api_prepare_only
#define _MOCK_API_PTR_4 &uhc_api_mock_api_no_bus
#define MOCK_API_PTR(p) _MOCK_API_PTR_##p

#define UHC_API_MOCK_DEVICE_DEFINE(n)                                                              \
	static struct uhc_api_mock_priv uhc_api_mock_priv##n;                                      \
	static struct uhc_data uhc_api_mock_data##n = {                                            \
		.priv = &uhc_api_mock_priv##n,                                                     \
	};                                                                                         \
	DEVICE_DT_INST_DEFINE(n, mock_init, NULL, &uhc_api_mock_data##n, NULL, POST_KERNEL,        \
			      CONFIG_KERNEL_INIT_PRIORITY_DEVICE, MOCK_API_PTR(n));

#define DT_DRV_COMPAT zephyr_uhc_api_mock

DT_INST_FOREACH_STATUS_OKAY(UHC_API_MOCK_DEVICE_DEFINE)
