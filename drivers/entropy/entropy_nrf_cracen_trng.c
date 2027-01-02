/*
 * Copyright (c) 2026 Nordic Semiconductor ASA
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <nrfx_cracen.h>
#include <hal/nrf_cracen_rng.h>
#include <zephyr/drivers/entropy.h>
#include <zephyr/drivers/misc/nordic_cracen/nordic_cracen.h>
#include <zephyr/sys/util.h>

#define DT_DRV_COMPAT nordic_nrf_cracen_trng

#define CRACEN_DEV DEVICE_DT_GET(DT_INST_PARENT(0))

/* The parent device initialises the CRACEN library and must be ready first */
BUILD_ASSERT(CONFIG_NORDIC_CRACEN_INIT_PRIORITY < CONFIG_ENTROPY_INIT_PRIORITY,
	     "NORDIC_CRACEN_INIT_PRIORITY must be lower than ENTROPY_INIT_PRIORITY");

/*
 * Fill @p buf in chunks of at most the TRNG FIFO size, the largest request nrfx accepts.
 * The CRACEN is acquired per chunk to bound the time it is held.
 *
 * Returns the number of bytes written, or a negative error if none were written.
 */
static int nrf_cracen_trng_get(uint8_t *buf, uint16_t len, k_timeout_t timeout)
{
	uint16_t done = 0U;

	while (done < len) {
		uint16_t chunk = MIN(len - done, (uint16_t)NRF_CRACEN_RNG_FIFO_SIZE);
		int ret;

		ret = nordic_cracen_acquire(CRACEN_DEV, timeout);
		if (ret < 0) {
			return (done > 0U) ? done : ret;
		}

		ret = nrfx_cracen_entropy_get(buf + done, chunk);

		nordic_cracen_release(CRACEN_DEV);

		if (ret < 0) {
			return (done > 0U) ? done : ret;
		}

		done += chunk;
	}

	return done;
}

static int nrf_cracen_trng_get_entropy_isr(const struct device *dev, uint8_t *buf, uint16_t len,
					   uint32_t flags)
{
	ARG_UNUSED(dev);

	/*
	 * Only NORDIC_CRACEN_SYNC_SEMAPHORE can fail to acquire the CRACEN, and it always
	 * downgrades the timeout to K_NO_WAIT in interrupt context.
	 */
	k_timeout_t timeout = ((flags & ENTROPY_BUSYWAIT) != 0U) ? K_FOREVER : K_NO_WAIT;

	return nrf_cracen_trng_get(buf, len, timeout);
}

static int nrf_cracen_trng_get_entropy(const struct device *dev, uint8_t *buf, uint16_t len)
{
	ARG_UNUSED(dev);

	int ret = nrf_cracen_trng_get(buf, len, K_FOREVER);

	if (ret < 0) {
		return ret;
	}

	return (ret == len) ? 0 : -EBUSY;
}

static DEVICE_API(entropy, nrf_cracen_trng_api_funcs) = {
	.get_entropy = nrf_cracen_trng_get_entropy,
	.get_entropy_isr = nrf_cracen_trng_get_entropy_isr,
};

static int nrf_cracen_trng_init(const struct device *dev)
{
	ARG_UNUSED(dev);

	return device_is_ready(CRACEN_DEV) ? 0 : -ENODEV;
}

DEVICE_DT_INST_DEFINE(0, nrf_cracen_trng_init, NULL, NULL, NULL, PRE_KERNEL_1,
		      CONFIG_ENTROPY_INIT_PRIORITY, &nrf_cracen_trng_api_funcs);
