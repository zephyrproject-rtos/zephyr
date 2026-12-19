/*
 * Copyright (c) 2026 Texas Instruments Incorporated
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/device.h>
#include <zephyr/drivers/basic_radio.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>

LOG_MODULE_REGISTER(basic_radio_cw, LOG_LEVEL_INF);

#define BASIC_RADIO_NODE DT_NODELABEL(basic_radio0)

static const struct device *const rf_dev = DEVICE_DT_GET(BASIC_RADIO_NODE);

#define CW_DURATION_MS 5000U

static struct k_sem tone_done_sem;

static void tone_done_cb(const struct device *dev, const struct basic_radio_evt *evt,
			 void *user_data)
{
	ARG_UNUSED(dev);
	ARG_UNUSED(user_data);

	if (evt->type == BASIC_RADIO_EVT_TONE_DONE) {
		if (evt->status == 0) {
			LOG_INF("Tone done");
		} else {
			LOG_ERR("Tone failed: %d", evt->status);
		}
		k_sem_give(&tone_done_sem);
	}
}

int main(void)
{
	int ret;

	if (!device_is_ready(rf_dev)) {
		LOG_ERR("basic_radio device not ready");
		return -ENODEV;
	}

	struct basic_radio_caps caps;

	ret = basic_radio_get_caps(rf_dev, &caps);
	if (ret == 0) {
		LOG_INF("caps: flags=0x%08x freq=%llu-%llu Hz power=%d..%d dBm", caps.flags,
			(unsigned long long)caps.freq_min, (unsigned long long)caps.freq_max,
			caps.tx_power_min_dbm, caps.tx_power_max_dbm);
	}

	LOG_INF("Emitting CW for %u ms", CW_DURATION_MS);
	k_sem_init(&tone_done_sem, 0, 1);

	/* No FREQUENCY or POWER flag, so the default PHY's frequency and TX power are used */
	struct basic_radio_tone_params tone_params = {
		.flags = 0U,
		.duration_us = CW_DURATION_MS * 1000U,
	};

	ret = basic_radio_tone_async(rf_dev, &tone_params, tone_done_cb, NULL);
	if (ret != 0) {
		LOG_ERR("tone_async failed: %d", ret);
		return ret;
	}

	k_sem_take(&tone_done_sem, K_FOREVER);

	LOG_INF("CW done");
	return 0;
}
