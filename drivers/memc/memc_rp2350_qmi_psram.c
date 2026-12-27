/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

#define DT_DRV_COMPAT raspberrypi_rp2350_qmi_psram

#include <errno.h>

#include <zephyr/device.h>
#include <zephyr/drivers/pinctrl.h>
#include <zephyr/irq.h>
#include <zephyr/logging/log.h>
#include <zephyr/multi_heap/shared_multi_heap.h>

#include <hardware/flash.h>
#include <hardware/psram.h>

LOG_MODULE_REGISTER(memc_rp2350_qmi_psram, CONFIG_MEMC_LOG_LEVEL);

/* The QMI has two chip selects. The boot flash is on the first one. */
#define PSRAM_CS 1U

struct memc_rp2350_qmi_psram_config {
	const struct pinctrl_dev_config *pcfg;
	uintptr_t base;
	size_t size;
	uint32_t max_frequency;
	uint32_t max_select_ns;
	uint32_t min_deselect_ns;
};

static int memc_rp2350_qmi_psram_init(const struct device *dev)
{
	const struct memc_rp2350_qmi_psram_config *config = dev->config;
	const struct pinctrl_state *state;
	unsigned int key;
	size_t size;
	int ret;

	ret = pinctrl_lookup_state(config->pcfg, PINCTRL_STATE_DEFAULT, &state);
	if (ret < 0) {
		return ret;
	}

	ret = pinctrl_apply_state_direct(config->pcfg, state);
	if (ret < 0) {
		return ret;
	}

	flash_devinfo_set_cs_gpio(PSRAM_CS, state->pins[0].pin_num);

	/* Code in flash, such as interrupt handlers, cannot run while the QMI sends commands. */
	key = irq_lock();
	size = psram_detect_size();
	irq_unlock(key);

	if (size == 0U) {
		LOG_ERR("No PSRAM found");
		return -ENODEV;
	}

	if (size < config->size) {
		LOG_ERR("Found %zu bytes of PSRAM, expected %zu", size, config->size);
		return -EINVAL;
	}

	flash_devinfo_set_cs_size(PSRAM_CS, flash_devinfo_bytes_to_size(size));

	ret = psram_configure_params(config->max_frequency, config->max_select_ns,
				     config->min_deselect_ns);
	if (ret != PICO_OK) {
		LOG_ERR("Invalid PSRAM timing");
		return -EINVAL;
	}

	/* This also makes the flash driver set up the PSRAM again after each erase and write. */
	key = irq_lock();
	ret = psram_reinitialize();
	irq_unlock(key);

	if (ret != PICO_OK) {
		LOG_ERR("PSRAM setup failed (%d)", ret);
		return -EIO;
	}

	if (IS_ENABLED(CONFIG_SHARED_MULTI_HEAP)) {
		struct shared_multi_heap_region region = {
			.attr = SMH_REG_ATTR_EXTERNAL,
			.addr = config->base,
			.size = config->size,
		};

		ret = shared_multi_heap_pool_init();
		if ((ret < 0) && (ret != -EALREADY)) {
			return ret;
		}

		ret = shared_multi_heap_add(&region, NULL);
		if (ret < 0) {
			return ret;
		}
	}

	return 0;
}

PINCTRL_DT_INST_DEFINE(0);

static const struct memc_rp2350_qmi_psram_config memc_rp2350_qmi_psram_cfg = {
	.pcfg = PINCTRL_DT_INST_DEV_CONFIG_GET(0),
	.base = DT_INST_REG_ADDR(0),
	.size = DT_INST_REG_SIZE(0),
	.max_frequency = DT_INST_PROP(0, max_frequency),
	.max_select_ns = DT_INST_PROP(0, max_select_ns),
	.min_deselect_ns = DT_INST_PROP(0, min_deselect_ns),
};

DEVICE_DT_INST_DEFINE(0, memc_rp2350_qmi_psram_init, NULL, NULL, &memc_rp2350_qmi_psram_cfg,
		      POST_KERNEL, CONFIG_MEMC_INIT_PRIORITY, NULL);
