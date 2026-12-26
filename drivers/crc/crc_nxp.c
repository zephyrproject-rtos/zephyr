/*
 * Copyright 2025-2026 NXP
 * SPDX-License-Identifier: Apache-2.0
 */

#define DT_DRV_COMPAT nxp_crc

#include <zephyr/drivers/crc.h>
#include <zephyr/drivers/clock_control.h>
#include <zephyr/drivers/reset.h>
#include <zephyr/logging/log.h>
#include <zephyr/pm/device.h>
#include <zephyr/pm/device_runtime.h>
#include <zephyr/pm/policy.h>
#include <zephyr/sys/bit_rev.h>
#include <zephyr/sys/util.h>
LOG_MODULE_REGISTER(nxp_crc, CONFIG_CRC_LOG_LEVEL);

/* Namespace collision process: there are crc_result_t defined in both mcux and Zephyr */
#define crc_result_t mcux_crc_result_t
#include "fsl_crc.h"
#undef crc_result_t

struct crc_nxp_config {
	CRC_Type *base;
	const struct device *clock_dev;
	clock_control_subsys_t clock_subsys;
	struct reset_dt_spec reset;
};

struct crc_nxp_data {
	struct k_sem lock;
#ifdef CONFIG_PM_DEVICE_RUNTIME
	/*
	 * Serialize transactions through runtime put. PM callbacks take the
	 * hardware lock, so get and put must run outside that lock.
	 * A failed suspend leaves one reference for the next transaction.
	 */
	struct k_sem runtime_lock;
	bool runtime_ref_held;
#endif
	bool powered;
	bool active;
};

static inline void crc_nxp_lock(const struct device *dev)
{
	struct crc_nxp_data *data = dev->data;

	k_sem_take(&data->lock, K_FOREVER);
}

static inline void crc_nxp_unlock(const struct device *dev)
{
	struct crc_nxp_data *data = dev->data;

	k_sem_give(&data->lock);
}

static int crc_nxp_clock_on(const struct crc_nxp_config *config)
{
	if (config->clock_dev == NULL) {
		return 0;
	}

	return clock_control_on(config->clock_dev, config->clock_subsys);
}

static int crc_nxp_clock_off(const struct crc_nxp_config *config)
{
	if (config->clock_dev == NULL) {
		return 0;
	}

	return clock_control_off(config->clock_dev, config->clock_subsys);
}

static int crc_nxp_turn_on(const struct device *dev)
{
	const struct crc_nxp_config *config = dev->config;
	struct crc_nxp_data *data = dev->data;
	int cleanup_ret;
	int ret;

	data->powered = false;
	data->active = false;

	ret = crc_nxp_clock_on(config);
	if (ret != 0) {
		return ret;
	}

	if (config->reset.dev != NULL) {
		ret = reset_line_deassert_dt(&config->reset);
		if (ret != 0) {
			cleanup_ret = crc_nxp_clock_off(config);
			if (cleanup_ret != 0) {
				LOG_ERR("Failed to gate clock after reset error (%d)", cleanup_ret);
			}
			return ret;
		}
	}

	ret = crc_nxp_clock_off(config);
	if (ret != 0) {
		return ret;
	}

	data->powered = true;
	return 0;
}

static int crc_nxp_resume(const struct device *dev)
{
	const struct crc_nxp_config *config = dev->config;
	struct crc_nxp_data *data = dev->data;
	int ret;

	if (!data->powered) {
		return -EIO;
	}

	ret = crc_nxp_clock_on(config);
	if (ret != 0) {
		return ret;
	}

	data->active = true;
	return 0;
}

static int crc_nxp_suspend(const struct device *dev)
{
	const struct crc_nxp_config *config = dev->config;
	struct crc_nxp_data *data = dev->data;
	int ret;

#ifdef CONFIG_PM_DEVICE_RUNTIME
	bool runtime_enabled = pm_device_runtime_is_enabled(dev);

	/* Runtime PM enable suspends an active device before enabling it. */
	if (!runtime_enabled && k_sem_take(&data->runtime_lock, K_NO_WAIT) != 0) {
		return -EBUSY;
	}
#endif

	ret = crc_nxp_clock_off(config);
	if (ret == 0) {
		data->active = false;
	}

#ifdef CONFIG_PM_DEVICE_RUNTIME
	if (!runtime_enabled) {
		if (ret == 0) {
			/* Re-enabling Runtime PM resets the core's usage count. */
			data->runtime_ref_held = false;
		}
		k_sem_give(&data->runtime_lock);
	}
#endif
	return ret;
}

static int crc_nxp_pm_action(const struct device *dev, enum pm_device_action action)
{
	struct crc_nxp_data *data = dev->data;
	int ret;

	if (k_sem_take(&data->lock, K_NO_WAIT) != 0) {
		return -EBUSY;
	}

	switch (action) {
	case PM_DEVICE_ACTION_TURN_ON:
		ret = crc_nxp_turn_on(dev);
		break;
	case PM_DEVICE_ACTION_RESUME:
		ret = crc_nxp_resume(dev);
		break;
	case PM_DEVICE_ACTION_SUSPEND:
		ret = crc_nxp_suspend(dev);
		break;
	case PM_DEVICE_ACTION_TURN_OFF:
		data->powered = false;
		data->active = false;
		ret = 0;
		break;
	default:
		ret = -ENOTSUP;
		break;
	}

	k_sem_give(&data->lock);
	return ret;
}

static int crc_nxp_prepare_config(const struct device *dev, const struct crc_ctx *ctx,
				  crc_config_t *cfg, bool *use32)
{
	const struct crc_nxp_config *config = dev->config;

	ARG_UNUSED(config);

	if ((ctx == NULL) || (cfg == NULL)) {
		return -EINVAL;
	}

	cfg->polynomial = ctx->polynomial;
	cfg->seed = ctx->seed;
	cfg->reflectIn = (ctx->reversed & CRC_FLAG_REVERSE_INPUT) != 0U;
	cfg->reflectOut = (ctx->reversed & CRC_FLAG_REVERSE_OUTPUT) != 0U;
	cfg->complementChecksum = false;
	cfg->crcResult = kCrcFinalChecksum;

	switch (ctx->type) {
	case CRC16:
	case CRC16_ANSI:
		if (ctx->polynomial != CRC16_POLY) {
			return -EINVAL;
		}
		cfg->seed &= 0xFFFFU;
		cfg->crcBits = kCrcBits16;
		*use32 = false;
		break;
	case CRC16_CCITT:
	case CRC16_ITU_T:
		if (ctx->polynomial != CRC16_CCITT_POLY) {
			return -EINVAL;
		}
		cfg->seed &= 0xFFFFU;
		cfg->crcBits = kCrcBits16;
		*use32 = false;
		break;
	case CRC32_C:
		if (ctx->polynomial != CRC32C_POLY) {
			return -EINVAL;
		}
		cfg->crcBits = kCrcBits32;
		*use32 = true;
		break;
	case CRC32_IEEE:
		if (ctx->polynomial != CRC32_IEEE_POLY) {
			return -EINVAL;
		}
		cfg->crcBits = kCrcBits32;
		cfg->complementChecksum = true; /* IEEE requires final XOR */
		*use32 = true;
		break;
	case CRC32_MPEG2:
		if (ctx->polynomial != CRC32_IEEE_POLY) {
			return -EINVAL;
		}
		cfg->crcBits = kCrcBits32;
		/* MPEG-2 uses no input/output reflection and no final XOR */
		*use32 = true;
		break;
	default:
		return -ENOTSUP;
	}

	/* Convert seeds in result bit order to the MSB-first hardware register. */
	if (cfg->reflectOut) {
		cfg->seed = *use32 ? sys_bit_rev32(cfg->seed) : sys_bit_rev16(cfg->seed);
	}

	return 0;
}

static int crc_nxp_acquire_transaction(const struct device *dev)
{
#ifdef CONFIG_PM_DEVICE_RUNTIME
	struct crc_nxp_data *data = dev->data;
	int ret;

	k_sem_take(&data->runtime_lock, K_FOREVER);
	if (!pm_device_runtime_is_enabled(dev)) {
		crc_nxp_lock(dev);
		/* An inactive device can be enabled without a suspend callback. */
		if (!pm_device_runtime_is_enabled(dev)) {
			data->runtime_ref_held = false;
			return 0;
		}
		crc_nxp_unlock(dev);
	}

	if (!data->runtime_ref_held) {
		ret = pm_device_runtime_get(dev);
		if (ret != 0) {
			LOG_ERR_PM_DEVICE_RUNTIME_GET(dev, ret);
			k_sem_give(&data->runtime_lock);
			return ret;
		}

		data->runtime_ref_held = pm_device_runtime_is_enabled(dev);
	}
#endif
	crc_nxp_lock(dev);
	return 0;
}

static void crc_nxp_runtime_put(const struct device *dev)
{
#ifdef CONFIG_PM_DEVICE_RUNTIME
	struct crc_nxp_data *data = dev->data;

	if (!pm_device_runtime_is_enabled(dev)) {
		data->runtime_ref_held = false;
	} else if (data->runtime_ref_held) {
		int ret = pm_device_runtime_put(dev);

		/* Even -EALREADY can come from a failed suspend with usage still held. */
		data->runtime_ref_held = (ret != 0) && (pm_device_runtime_usage(dev) > 0);
		if (ret != 0) {
			LOG_ERR_PM_DEVICE_RUNTIME_PUT(dev, ret);
		}
	}

	k_sem_give(&data->runtime_lock);
#else
	ARG_UNUSED(dev);
#endif
}

static void crc_nxp_release_transaction(const struct device *dev)
{
	pm_policy_device_power_lock_put(dev);
	pm_device_busy_clear(dev);
	crc_nxp_unlock(dev);
	crc_nxp_runtime_put(dev);
}

static int crc_nxp_begin(const struct device *dev, struct crc_ctx *ctx)
{
	const struct crc_nxp_config *config = dev->config;
	struct crc_nxp_data *data = dev->data;
	crc_config_t cfg;
	bool use32 = false;
	int ret;

	if ((ctx == NULL) || (ctx->state != CRC_STATE_IDLE)) {
		return -EINVAL;
	}

	ret = crc_nxp_prepare_config(dev, ctx, &cfg, &use32);
	if (ret != 0) {
		return ret;
	}

	ret = crc_nxp_acquire_transaction(dev);
	if (ret != 0) {
		return ret;
	}

	if (!data->active || ctx->state != CRC_STATE_IDLE) {
		ret = data->active ? -EINVAL : -EACCES;
		crc_nxp_unlock(dev);
		crc_nxp_runtime_put(dev);
		return ret;
	}

	pm_device_busy_set(dev);
	pm_policy_device_power_lock_get(dev);

	/* Initialize hardware with protocol settings and seed */
	CRC_Init(config->base, &cfg);

	ctx->state = CRC_STATE_IN_PROGRESS;

	return 0;
}

static int crc_nxp_update(const struct device *dev, struct crc_ctx *ctx, const void *buffer,
			  size_t bufsize)
{
	const struct crc_nxp_config *config = dev->config;

	if ((ctx == NULL) || ctx->state != CRC_STATE_IN_PROGRESS) {
		return -EINVAL;
	}

	/* Allow zero-length updates */
	if ((bufsize > 0U) && (buffer == NULL)) {
		ctx->state = CRC_STATE_IDLE;
		crc_nxp_release_transaction(dev);
		return -EINVAL;
	}

	if (bufsize > 0U) {
		CRC_WriteData(config->base, (const uint8_t *)buffer, bufsize);
	}

	/* Keep an updated result for streaming verification */
	if ((ctx->type == CRC32_C) || (ctx->type == CRC32_IEEE) ||
	    (ctx->type == CRC32_MPEG2)) {
		ctx->result = CRC_Get32bitResult(config->base);
	} else {
		ctx->result = (uint32_t)CRC_Get16bitResult(config->base);
	}

	return 0;
}

static int crc_nxp_finish(const struct device *dev, struct crc_ctx *ctx)
{
	const struct crc_nxp_config *config = dev->config;

	if ((ctx == NULL) || ctx->state != CRC_STATE_IN_PROGRESS) {
		return -EINVAL;
	}

	/* Read final result */
	if ((ctx->type == CRC32_C) || (ctx->type == CRC32_IEEE) ||
	    (ctx->type == CRC32_MPEG2)) {
		ctx->result = CRC_Get32bitResult(config->base);
	} else {
		ctx->result = (uint32_t)CRC_Get16bitResult(config->base);
	}

	ctx->state = CRC_STATE_IDLE;

	/* A failed suspend does not invalidate the completed checksum. */
	crc_nxp_release_transaction(dev);
	return 0;
}

static DEVICE_API(crc, crc_nxp_driver_api) = {
	.begin = crc_nxp_begin,
	.update = crc_nxp_update,
	.finish = crc_nxp_finish,
};

static int crc_nxp_init(const struct device *dev)
{
	const struct crc_nxp_config *config = dev->config;
	struct crc_nxp_data *data = dev->data;

	if (config->clock_dev != NULL) {
		if (!device_is_ready(config->clock_dev)) {
			return -ENODEV;
		}
	}

	if (config->reset.dev != NULL) {
		if (!device_is_ready(config->reset.dev)) {
			return -ENODEV;
		}
	}

	k_sem_init(&data->lock, 1, 1);
#ifdef CONFIG_PM_DEVICE_RUNTIME
	k_sem_init(&data->runtime_lock, 1, 1);
#endif
	data->powered = false;
	data->active = false;

	return pm_device_driver_init(dev, crc_nxp_pm_action);
}

#define CRC_NXP_CLOCK_DEV(inst)                                                                    \
	COND_CODE_1(DT_INST_NODE_HAS_PROP(inst, clocks),                                       \
		    (DEVICE_DT_GET(DT_INST_CLOCKS_CTLR(inst))), (NULL))

#define CRC_NXP_CLOCK_SUBSYS(inst)                                                                 \
	COND_CODE_1(DT_INST_NODE_HAS_PROP(inst, clocks),                                       \
		    ((clock_control_subsys_t)DT_INST_CLOCKS_CELL(inst, name)),                     \
		    ((clock_control_subsys_t)0U))

#define CRC_NXP_INIT(inst)                                                                         \
	static struct crc_nxp_data crc_nxp_data_##inst;                                            \
	PM_DEVICE_DT_INST_DEFINE(inst, crc_nxp_pm_action);                                         \
	static const struct crc_nxp_config crc_nxp_config_##inst = {                               \
		.base = (CRC_Type *)DT_INST_REG_ADDR(inst),                                        \
		.clock_dev = CRC_NXP_CLOCK_DEV(inst),                                              \
		.clock_subsys = CRC_NXP_CLOCK_SUBSYS(inst),                                        \
		.reset = RESET_DT_SPEC_INST_GET_OR(inst, {0}),                                     \
	};                                                                                         \
	DEVICE_DT_INST_DEFINE(inst, crc_nxp_init, PM_DEVICE_DT_INST_GET(inst),                     \
			      &crc_nxp_data_##inst, &crc_nxp_config_##inst, POST_KERNEL,           \
			      CONFIG_CRC_DRIVER_INIT_PRIORITY, &crc_nxp_driver_api);

DT_INST_FOREACH_STATUS_OKAY(CRC_NXP_INIT)
