/*
 * Copyright (c) 2026 Nordic Semiconductor ASA
 * SPDX-License-Identifier: Apache-2.0
 */


#define DT_DRV_COMPAT nordic_nrf_gswdt

#include <zephyr/kernel.h>
#include <zephyr/drivers/mbox.h>
#include <zephyr/drivers/watchdog.h>
#if defined(CONFIG_NRFS_GSWDT_SERVICE_ENABLED)
#include <nrfs_backend_ipc_service.h>
#include <nrfs_gswdt.h>
#endif

/* Driver for Nordic Global Software Watchdog Timer (GSWDT)
 *
 * The GSWDT is a software-based watchdog that can be used in conjunction with
 * the MBOX peripheral to provide a watchdog functionality. The driver sends
 * messages to the system controller through the MBOX interface to feed the
 * watchdog.
 * Maximum timeout can be configured using gswdt service if enabled, otherwise it is fixed
 * and is set to 6s. Minimum feed interval should be less than the maximum timeout
 * to avoid watchdog expiration. Too short feeding intervals may cause increased
 * power consumption.
 *
 * During wdt_nrf_gswdt_setup the driver sends a message to the system controller to start
 * the watchdog.
 * After that, the driver expects periodic calls to wdt_nrf_gswdt_feed to keep the watchdog from
 * expiring. If the watchdog expires, the system controller will reset the SoC.
 * Disable functionality is not supported, as the GSWDT cannot be disabled once started.
 *
 * This watchdog timer can be disabled only if the gswdt service is enabled otherwise it cannot
 * be disabled once started.
 */

 #define WDT_NRF_GSWDT_DEFAULT_TIMEOUT_MS 6000

struct wdt_nrf_gswdt_config {
	struct mbox_dt_spec gswdt_mbox;
};

struct wdt_nrf_gswdt_data {
	struct k_spinlock lock;
	bool enabled;
};

static int wdt_nrf_gswdt_setup(const struct device *dev, uint8_t options)
{
	DEVICE_DT_INST_ASSUME_ANY(dev);

	if (options != 0U) {
		return -ENOTSUP;
	}

	const struct mbox_dt_spec *gswdt_mbox =
		&((const struct wdt_nrf_gswdt_config *)dev->config)->gswdt_mbox;
	struct wdt_nrf_gswdt_data *data = dev->data;

	int ret = mbox_send_dt(gswdt_mbox, NULL);

	if (ret == 0) {
		k_spinlock_key_t key = k_spin_lock(&data->lock);

		data->enabled = true;
		k_spin_unlock(&data->lock, key);
	}

	return ret;
}

static int wdt_nrf_gswdt_disable(const struct device *dev)
{
	DEVICE_DT_INST_ASSUME_ANY(dev);

	struct wdt_nrf_gswdt_data *data = dev->data;

#if defined(CONFIG_NRFS_GSWDT_SERVICE_ENABLED)
	/*
	 * Clear the flag under the spinlock first so that any concurrent feed
	 * that has not yet entered its own critical section will see the device
	 * as disabled.  Any feed already inside its critical section will finish
	 * before we acquire the lock, giving us a clean boundary.
	 */
	k_spinlock_key_t key = k_spin_lock(&data->lock);

	data->enabled = false;
	k_spin_unlock(&data->lock, key);

	nrfs_err_t err = nrfs_gswdt_stop(NULL);

	if (err != NRFS_SUCCESS) {
		return -EIO;
	}
	return 0;
#else
	ARG_UNUSED(data);
	return -EPERM;
#endif
}

static int wdt_nrf_gswdt_install_timeout(const struct device *dev,
					 const struct wdt_timeout_cfg *cfg)
{
	ARG_UNUSED(dev);
	if (cfg->callback != NULL) {
		return -ENOTSUP;
	}

	if (cfg->flags != WDT_FLAG_RESET_SOC) {
		return -ENOTSUP;
	}

	if (cfg->window.min != 0U) {
		return -EINVAL;
	}

	if (cfg->window.max == 0U) {
		return -EINVAL;
	}

#if defined(CONFIG_NRFS_GSWDT_SERVICE_ENABLED)
	nrfs_err_t status = nrfs_gswdt_timeout_set(cfg->window.max, NULL);

	if (status != NRFS_SUCCESS) {
		return -EIO;
	}
#else
	if (cfg->window.max != WDT_NRF_GSWDT_DEFAULT_TIMEOUT_MS) {
		return -EINVAL;
	}
#endif
	return 0;
}

static int wdt_nrf_gswdt_feed(const struct device *dev, int channel_id)
{
	DEVICE_DT_INST_ASSUME_ANY(dev);

	ARG_UNUSED(channel_id);

	const struct mbox_dt_spec *gswdt_mbox =
		&((const struct wdt_nrf_gswdt_config *)dev->config)->gswdt_mbox;
	struct wdt_nrf_gswdt_data *data = dev->data;

	/*
	 * Hold the spinlock across both the state check and mbox_send_dt so
	 * that a concurrent wdt_nrf_gswdt_disable cannot clear the flag in
	 * between. mbox_send_dt is a non-blocking register write
	 * and is safe to call under a spinlock.
	 */
	k_spinlock_key_t key = k_spin_lock(&data->lock);

	if (!data->enabled) {
		k_spin_unlock(&data->lock, key);
		return -EINVAL;
	}

	int ret = mbox_send_dt(gswdt_mbox, NULL);

	k_spin_unlock(&data->lock, key);

	return ret;
}

static DEVICE_API(wdt, wdt_nrf_gswdt_driver_api) = {
	.setup = wdt_nrf_gswdt_setup,
	.disable = wdt_nrf_gswdt_disable,
	.install_timeout = wdt_nrf_gswdt_install_timeout,
	.feed = wdt_nrf_gswdt_feed,
};

#if defined(CONFIG_NRFS_GSWDT_SERVICE_ENABLED)
static void wdt_nrf_nrfs_gswdt_handler(nrfs_gswdt_evt_t const *p_evt, void *context)
{
	switch (p_evt->type) {
	case NRFS_GSWDT_EVT_TIMEOUT_SET:
		break;
	case NRFS_GSWDT_EVT_STOP_DONE:
		break;
	case NRFS_GSWDT_EVT_REJECT:
		break;
	default:
		break;
	}
}
#endif

static int wdt_nrf_gswdt_init(const struct device *dev)
{
	DEVICE_DT_INST_ASSUME_ANY(dev);

	const struct mbox_dt_spec *gswdt_mbox =
		&((const struct wdt_nrf_gswdt_config *)dev->config)->gswdt_mbox;

	int ret = mbox_is_ready_dt(gswdt_mbox) ? 0 : -ENODEV;

	if (ret < 0) {
		return ret;
	}

#if defined(CONFIG_NRFS_GSWDT_SERVICE_ENABLED)
	nrfs_err_t err;

	err = nrfs_backend_wait_for_connection(K_FOREVER);
	if (err != NRFS_SUCCESS) {
		return -EIO;
	}

	err = nrfs_gswdt_init(wdt_nrf_nrfs_gswdt_handler);
	if (err != NRFS_SUCCESS) {
		return -EIO;
	}
#endif
	return ret;
}

#if defined(CONFIG_NRFS_GSWDT_SERVICE_ENABLED)
#define GSWDT_INIT_PRIORITY UTIL_INC(CONFIG_NRFS_BACKEND_IPC_SERVICE_INIT_PRIO)
#else
#define GSWDT_INIT_PRIORITY UTIL_INC(CONFIG_MBOX_INIT_PRIORITY)
#endif

#define GSWDT_INIT(inst)									\
	static const struct wdt_nrf_gswdt_config wdt_nrf_gswdt_config_##inst = {		\
		.gswdt_mbox = MBOX_DT_SPEC_GET(DT_PHANDLE(DT_INST(inst, nordic_nrf_gswdt),	\
		mbox), tx)									\
	};											\
	static struct wdt_nrf_gswdt_data wdt_nrf_gswdt_data_##inst;				\
	DEVICE_DT_INST_DEFINE(inst,								\
	wdt_nrf_gswdt_init,									\
	NULL,											\
	&wdt_nrf_gswdt_data_##inst,								\
	&wdt_nrf_gswdt_config_##inst,								\
	POST_KERNEL,										\
	GSWDT_INIT_PRIORITY,									\
	&wdt_nrf_gswdt_driver_api);

DT_INST_FOREACH_STATUS_OKAY(GSWDT_INIT)
