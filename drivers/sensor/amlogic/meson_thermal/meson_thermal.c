/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Process Mission
 * SPDX-License-Identifier: Apache-2.0
 */

#include <errno.h>
#include <stddef.h>
#include <stdint.h>

#include <zephyr/device.h>
#include <zephyr/devicetree.h>
#include <zephyr/drivers/clock_control.h>
#include <zephyr/drivers/sensor.h>
#include <zephyr/drivers/syscon.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/sys/atomic.h>
#include <zephyr/sys/device_mmio.h>
#include <zephyr/sys/sys_io.h>
#include <zephyr/sys/util.h>

LOG_MODULE_REGISTER(meson_thermal, CONFIG_SENSOR_LOG_LEVEL);

#define TS_CFG1  0x04U
#define TS_STAT0 0x40U

#define TS_ANALOG_RESET ((uint32_t)GENMASK(12, 11))
#define TS_VCM_ENABLE   ((uint32_t)BIT(10))
#define TS_VBG_ENABLE   ((uint32_t)BIT(9))
#define TS_FILTER       ((uint32_t)BIT(5))
#define TS_DEM_ENABLE   ((uint32_t)BIT(3))
#define TS_CHANNEL      ((uint32_t)GENMASK(2, 0))
#define TS_FILTER_LOCK  ((uint32_t)BIT(16))
#define TS_CODE         ((uint32_t)GENMASK(15, 0))

#define TS_TRIM_VALID     ((uint32_t)(BIT(31) | GENMASK(27, 26)))
#define TS_TRIM_SIGN      ((uint32_t)BIT(15))
#define TS_TRIM_MAGNITUDE ((uint32_t)GENMASK(14, 0))
#define TS_CPU_TRIM       0x128U
#define TS_DDR_TRIM       0xf0U

#define TS_STARTUP_TIMEOUT_US 100000U
#define TS_STARTUP_POLL_US    100U

struct meson_thermal_config {
	DEVICE_MMIO_ROM;
	const struct device *clock_dev;
	clock_control_subsys_t clock_id;
	const struct device *ao_secure;
	uint32_t trim_offset;
};

struct meson_thermal_data {
	DEVICE_MMIO_RAM;
	int32_t trim;
	atomic_t sample;
};

static int meson_thermal_sample_fetch(const struct device *dev, enum sensor_channel chan)
{
	struct meson_thermal_data *data = dev->data;
	uint32_t stat;

	if ((chan != SENSOR_CHAN_ALL) && (chan != SENSOR_CHAN_DIE_TEMP)) {
		return -ENOTSUP;
	}

	/* The filter runs continuously. Its latest result is valid once locked. */
	stat = sys_read32(DEVICE_MMIO_GET(dev) + TS_STAT0);
	if ((stat & TS_FILTER_LOCK) == 0U) {
		return -EAGAIN;
	}

	stat &= TS_CODE;
	(void)atomic_set(&data->sample, (atomic_val_t)stat);
	return 0;
}

static int meson_thermal_channel_get(const struct device *dev, enum sensor_channel chan,
				     struct sensor_value *val)
{
	const struct meson_thermal_data *data = dev->data;
	int64_t code;
	int64_t denominator;
	int64_t numerator;
	int64_t milli;

	if (chan != SENSOR_CHAN_DIE_TEMP) {
		return -ENOTSUP;
	}
	if (val == NULL) {
		return -EINVAL;
	}

	/*
	 * The 16-bit fractional conversion code R and signed trim C give
	 * T = 941.1 * (4.24 * R / (65536 + 3.24 * R) + C / 65536) - 315.9.
	 * Use a common denominator to retain precision when converting to mC.
	 */
	code = (int64_t)atomic_get(&data->sample);
	denominator = 100LL * 65536LL + 324LL * code;
	numerator = 424LL * code * 65536LL + (int64_t)data->trim * denominator;
	denominator *= 65536LL;
	milli = (941100LL * numerator - 315900LL * denominator) / denominator;

	return sensor_value_from_milli(val, milli);
}

static int meson_thermal_init(const struct device *dev)
{
	const struct meson_thermal_config *config = dev->config;
	struct meson_thermal_data *data = dev->data;
	uint32_t trim;
	uint32_t magnitude;
	uint32_t ctrl;
	mm_reg_t base;
	int ret;

	if (!device_is_ready(config->ao_secure)) {
		LOG_ERR_DEVICE_NOT_READY(config->ao_secure);
		return -ENODEV;
	}
	if (!device_is_ready(config->clock_dev)) {
		LOG_ERR_DEVICE_NOT_READY(config->clock_dev);
		return -ENODEV;
	}

	ret = syscon_read_reg(config->ao_secure, config->trim_offset, &trim);
	if (ret != 0) {
		return ret;
	}
	if ((trim & TS_TRIM_VALID) == 0U) {
		LOG_ERR("Invalid factory temperature calibration");
		return -EINVAL;
	}
	magnitude = trim & TS_TRIM_MAGNITUDE;
	data->trim = (int32_t)magnitude;
	if ((trim & TS_TRIM_SIGN) != 0U) {
		data->trim = -data->trim;
	}

	DEVICE_MMIO_MAP(dev, K_MEM_CACHE_NONE);
	base = DEVICE_MMIO_GET(dev);

	/* Both temperature sensors use the same continuously enabled clock. */
	ret = clock_control_on(config->clock_dev, config->clock_id);
	if ((ret != 0) && (ret != -EALREADY)) {
		return ret;
	}

	/* Preserve firmware's filter timing and hardware overtemperature policy. */
	ctrl = sys_read32(base + TS_CFG1);
	ctrl &= ~(TS_ANALOG_RESET | TS_CHANNEL);
	ctrl |= TS_VCM_ENABLE | TS_VBG_ENABLE | TS_FILTER | TS_DEM_ENABLE | 3U;
	sys_write32(ctrl, base + TS_CFG1);

	for (uint32_t elapsed = 0U; elapsed < TS_STARTUP_TIMEOUT_US;
	     elapsed += TS_STARTUP_POLL_US) {
		if (meson_thermal_sample_fetch(dev, SENSOR_CHAN_DIE_TEMP) == 0) {
			return 0;
		}
		k_busy_wait(TS_STARTUP_POLL_US);
	}
	if (meson_thermal_sample_fetch(dev, SENSOR_CHAN_DIE_TEMP) == 0) {
		return 0;
	}

	LOG_ERR("Temperature filter did not lock");
	return -ETIMEDOUT;
}

static DEVICE_API(sensor, meson_thermal_api) = {
	.sample_fetch = meson_thermal_sample_fetch,
	.channel_get = meson_thermal_channel_get,
};

#define AO_SECURE(node_id) DT_PHANDLE(node_id, amlogic_ao_secure)

#define MESON_THERMAL_DEFINE(node_id, offset)                                                      \
	BUILD_ASSERT((size_t)DT_REG_SIZE(node_id) >= TS_STAT0 + 4U,                                \
		     "Temperature register range too small");                                      \
	BUILD_ASSERT((size_t)DT_REG_SIZE(AO_SECURE(node_id)) >= (offset) + 4U,                     \
		     "AO secure register range too small");                                        \
	BUILD_ASSERT(DT_NODE_HAS_COMPAT(AO_SECURE(node_id), syscon) != 0 &&                        \
			     DT_NODE_HAS_STATUS_OKAY(AO_SECURE(node_id)) != 0 &&                   \
			     DT_PROP_OR(AO_SECURE(node_id), reg_io_width, 4) == 4,                 \
		     "Temperature trim requires an enabled 32-bit syscon");                        \
	static const struct meson_thermal_config meson_thermal_config_##node_id = {                \
		DEVICE_MMIO_ROM_INIT(node_id),                                                     \
		.clock_dev = DEVICE_DT_GET(DT_CLOCKS_CTLR(node_id)),                               \
		.clock_id = UINT_TO_POINTER(DT_CLOCKS_CELL(node_id, id)),                          \
		.ao_secure = DEVICE_DT_GET(AO_SECURE(node_id)),                                    \
		.trim_offset = (offset),                                                           \
	};                                                                                         \
	static struct meson_thermal_data meson_thermal_data_##node_id;                             \
	SENSOR_DEVICE_DT_DEFINE(node_id, meson_thermal_init, NULL, &meson_thermal_data_##node_id,  \
				&meson_thermal_config_##node_id, POST_KERNEL,                      \
				CONFIG_SENSOR_INIT_PRIORITY, &meson_thermal_api);

DT_FOREACH_STATUS_OKAY_VARGS(amlogic_g12a_cpu_thermal, MESON_THERMAL_DEFINE, TS_CPU_TRIM)
DT_FOREACH_STATUS_OKAY_VARGS(amlogic_g12a_ddr_thermal, MESON_THERMAL_DEFINE, TS_DDR_TRIM)
