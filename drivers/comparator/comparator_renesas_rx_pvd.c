/*
 * Copyright (c) 2026 Renesas Electronics Corporation
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#define DT_DRV_COMPAT renesas_rx_pvd

#include <soc.h>
#include <zephyr/drivers/comparator.h>
#include <zephyr/irq.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/sys/atomic.h>

#include <r_pvd.h>
#include <rp_pvd.h>

LOG_MODULE_REGISTER(renesas_rx_pvd, CONFIG_COMPARATOR_LOG_LEVEL);

#define PVD_RENESAS_RX_EVT_PENDING BIT(0)

enum pvd_action {
	PVD_ACTION_MI,
	PVD_ACTION_RESET,
	PVD_ACTION_NONE,
};

extern void pvd_pvd_isr(void);
extern uint32_t g_current_isr_number;

struct pvd_renesas_rx_data {
	pvd_instance_ctrl_t pvd_ctrl;
	voltage_detection_cfg_t pvd_config;
	comparator_callback_t user_cb;
	void *user_cb_data;
	atomic_t flags;
};

struct pvd_renesas_rx_config {
	bool reset_only;
	enum pvd_action action;
	void (*irq_config_func)(void);
};

static int pvd_renesas_rx_get_output(const struct device *dev)
{
	struct pvd_renesas_rx_data *data = dev->data;
	const struct pvd_renesas_rx_config *config = dev->config;
	voltage_detection_status_t status;
	fsp_err_t err;

	if (config->reset_only) {
		LOG_ERR("Get output is not supported on this PVD channel");
		return -ENOTSUP;
	}

	err = R_PVD_StatusGet(&data->pvd_ctrl, &status);
	if (err != FSP_SUCCESS) {
		LOG_ERR("Failed to get PVD status");
		return -EIO;
	}

	return status.current_state;
}

static int pvd_renesas_rx_set_trigger(const struct device *dev, enum comparator_trigger trigger)
{
	const struct pvd_renesas_rx_config *config = dev->config;
	struct pvd_renesas_rx_data *data = dev->data;
	bool trigger_set = trigger != COMPARATOR_TRIGGER_NONE;
	bool reset = config->action == PVD_ACTION_RESET;
	voltage_detection_voltage_slope_t voltage_slope = VOLTAGE_DETECTION_VOLTAGE_SLOPE_BOTH;
	fsp_err_t fsp_err;

	if (config->action == PVD_ACTION_NONE) {
		LOG_ERR("TRIGGER do not take effect when action is no action");
		return 0;
	}

	if (reset && trigger == COMPARATOR_TRIGGER_BOTH_EDGES) {
		LOG_ERR("Could not set both edges trigger when action is reset");
		return -EINVAL;
	}

	if (trigger_set) {
		switch (trigger) {
		case COMPARATOR_TRIGGER_RISING_EDGE:
			voltage_slope = VOLTAGE_DETECTION_VOLTAGE_SLOPE_RISING;
			break;
		case COMPARATOR_TRIGGER_FALLING_EDGE:
			voltage_slope = VOLTAGE_DETECTION_VOLTAGE_SLOPE_FALLING;
			break;
		case COMPARATOR_TRIGGER_BOTH_EDGES:
			voltage_slope = VOLTAGE_DETECTION_VOLTAGE_SLOPE_BOTH;
			break;
		default:
			return -EINVAL;
		}
	}

	fsp_err = RP_PVD_Enable(&data->pvd_ctrl, trigger_set);
	if (fsp_err != FSP_SUCCESS) {
		return -EIO;
	}

	if (trigger_set) {
		fsp_err = RP_PVD_TriggerSet(&data->pvd_ctrl, reset, voltage_slope);
		if (fsp_err != FSP_SUCCESS) {
			return -EIO;
		}
	}

	return 0;
}

static int pvd_renesas_rx_set_trigger_callback(const struct device *dev,
					       comparator_callback_t callback, void *user_data)
{
	struct pvd_renesas_rx_data *data = dev->data;
	const struct pvd_renesas_rx_config *config = dev->config;
	fsp_err_t fsp_err;
	bool enabled_status;

	if (config->reset_only) {
		LOG_ERR("PVD action is reset only, callback is not supported");
		return -ENOTSUP;
	}

	if (config->action == PVD_ACTION_NONE || config->action == PVD_ACTION_RESET) {
		LOG_ERR("Could not set callback for when action is not interrupt");
		return -ENOTSUP;
	}

	fsp_err = RP_PVD_IsEnable(&data->pvd_ctrl, &enabled_status);
	if (fsp_err != FSP_SUCCESS) {
		return -EIO;
	}

	fsp_err = RP_PVD_Enable(&data->pvd_ctrl, false);
	if (fsp_err != FSP_SUCCESS) {
		return -EIO;
	}

	unsigned int key = irq_lock();

	data->user_cb = callback;
	data->user_cb_data = user_data;

	irq_unlock(key);

	fsp_err = RP_PVD_Enable(&data->pvd_ctrl, enabled_status);
	if (fsp_err != FSP_SUCCESS) {
		return -EIO;
	}

	return 0;
}

static int pvd_renesas_rx_trigger_is_pending(const struct device *dev)
{
	struct pvd_renesas_rx_data *data = dev->data;
	const struct pvd_renesas_rx_config *config = dev->config;
	fsp_err_t fsp_err;

	if (config->reset_only) {
		LOG_ERR("Pending trigger check unsupported on reset-only PVD channel");
		return -ENOTSUP;
	}

	if (atomic_cas(&data->flags, PVD_RENESAS_RX_EVT_PENDING, 0)) {
		fsp_err = R_PVD_StatusClear(&data->pvd_ctrl);
		if (fsp_err != FSP_SUCCESS) {
			return -EIO;
		}

		return 1;
	}

	return 0;
}

static int pvd_renesas_rx_voltage_level_to_threshold(uint32_t voltage_level,
						     voltage_detection_threshold_t *threshold)
{
	switch (voltage_level) {
	case 314:
		*threshold = VOLTAGE_DETECTION_THRESHOLD_MONITOR_LEVEL_3_14V;
		break;
	case 310:
		*threshold = VOLTAGE_DETECTION_THRESHOLD_MONITOR_LEVEL_3_10V;
		break;
	case 308:
		*threshold = VOLTAGE_DETECTION_THRESHOLD_MONITOR_LEVEL_3_08V;
		break;
	case 285:
		*threshold = VOLTAGE_DETECTION_THRESHOLD_MONITOR_LEVEL_2_85V;
		break;
	case 283:
		*threshold = VOLTAGE_DETECTION_THRESHOLD_MONITOR_LEVEL_2_83V;
		break;
	case 280:
		*threshold = VOLTAGE_DETECTION_THRESHOLD_MONITOR_LEVEL_2_80V;
		break;
	case 262:
		*threshold = VOLTAGE_DETECTION_THRESHOLD_MONITOR_LEVEL_2_62V;
		break;
	case 233:
		*threshold = VOLTAGE_DETECTION_THRESHOLD_MONITOR_LEVEL_2_33V;
		break;
	case 190:
		*threshold = VOLTAGE_DETECTION_THRESHOLD_MONITOR_LEVEL_1_90V;
		break;
	case 186:
		*threshold = VOLTAGE_DETECTION_THRESHOLD_MONITOR_LEVEL_1_86V;
		break;
	case 174:
		*threshold = VOLTAGE_DETECTION_THRESHOLD_MONITOR_LEVEL_1_74V;
		break;
	case 171:
		*threshold = VOLTAGE_DETECTION_THRESHOLD_MONITOR_LEVEL_1_71V;
		break;
	default:
		LOG_ERR("Unsupported PVD voltage level: %u (hundredths of a volt)", voltage_level);
		return -EINVAL;
	}

	return 0;
}

static DEVICE_API(comparator, pvd_renesas_rx_api) = {
	.get_output = pvd_renesas_rx_get_output,
	.set_trigger = pvd_renesas_rx_set_trigger,
	.set_trigger_callback = pvd_renesas_rx_set_trigger_callback,
	.trigger_is_pending = pvd_renesas_rx_trigger_is_pending,
};

static int pvd_renesas_rx_init(const struct device *dev)
{
	fsp_err_t err;
	struct pvd_renesas_rx_data *data = dev->data;
	const struct pvd_renesas_rx_config *config = dev->config;
	voltage_detection_threshold_t threshold;
	int ret;

	ret = pvd_renesas_rx_voltage_level_to_threshold(data->pvd_config.voltage_threshold,
							&threshold);
	if (ret < 0) {
		return ret;
	}

	data->pvd_config.voltage_threshold = threshold;

	if (config->reset_only == true) {
		if (data->pvd_config.voltage_slope == VOLTAGE_DETECTION_VOLTAGE_SLOPE_RISING) {
			data->pvd_config.detection_response =
				VOLTAGE_DETECTION_RESPONSE_RESET_ON_RISING;
		} else {
			data->pvd_config.detection_response = VOLTAGE_DETECTION_RESPONSE_RESET;
		}
	} else {
		switch (config->action) {
		case PVD_ACTION_RESET:
			if (data->pvd_config.voltage_slope ==
			    VOLTAGE_DETECTION_VOLTAGE_SLOPE_RISING) {
				data->pvd_config.detection_response =
					VOLTAGE_DETECTION_RESPONSE_RESET_ON_RISING;
			} else {
				data->pvd_config.detection_response =
					VOLTAGE_DETECTION_RESPONSE_RESET;
			}
			break;
		case PVD_ACTION_MI:
			data->pvd_config.detection_response = VOLTAGE_DETECTION_RESPONSE_INTERRUPT;
			break;
		case PVD_ACTION_NONE:
			data->pvd_config.detection_response = VOLTAGE_DETECTION_RESPONSE_NONE;
			break;
		default:
			return -EINVAL;
		}
	}

	err = R_PVD_Open(&data->pvd_ctrl, &data->pvd_config);
	if (err != 0) {
		LOG_ERR("Failed to initialize PVD channel %d", data->pvd_config.monitor_number);
		return -EIO;
	}

	config->irq_config_func();

	return 0;
}

static void rx_pvd_callback(voltage_detection_callback_args_t *p_args)
{
	const struct device *dev = (const struct device *)(p_args->p_context);
	struct pvd_renesas_rx_data *data = dev->data;
	comparator_callback_t user_cb = data->user_cb;
	void *user_cb_data = data->user_cb_data;

	if (user_cb) {
		user_cb(dev, user_cb_data);
		return;
	}

	atomic_set(&data->flags, PVD_RENESAS_RX_EVT_PENDING);
}

#define PVD_RENESAS_RX_IRQ_INIT_FUNC_DEFINE(index)                                                 \
	COND_CODE_1(DT_INST_NODE_HAS_PROP(index, interrupts),                                     \
		    (IRQ_CONNECT(DT_INST_IRQ(index, irq), DT_INST_IRQ(index, priority),         \
				 pvd_renesas_rx_isr_##index, DEVICE_DT_INST_GET(index), 0);  \
		      irq_enable(DT_INST_IRQ(index, irq));),                                      \
		    ())

#define DIGITAL_FILTER_GET(index)                                                                  \
	COND_CODE_1(IS_EQ(DT_INST_PROP(index, noise_filter), 1),                                   \
		    (VOLTAGE_DETECTION_SAMPLE_CLOCK_DISABLED),                                    \
		    (UTIL_CAT(VOLTAGE_DETECTION_SAMPLE_CLOCK_LOCO_DIV_,                           \
			      DT_INST_PROP(index, noise_filter))))

#define IRQ_PARAMETER(index)                                                                       \
	COND_CODE_1(DT_INST_NODE_HAS_PROP(index, interrupts), (DT_INST_IRQ(index, irq)),           \
		    (FSP_INVALID_VECTOR))

#define IPL_PARAMETER(index)                                                                       \
	COND_CODE_1(DT_INST_NODE_HAS_PROP(index, interrupts), (DT_INST_IRQ(index, priority)),      \
		    (BSP_IRQ_DISABLED))

#define PVD_RENESAS_RX_INIT(index)                                                                 \
	BUILD_ASSERT(!DT_INST_PROP(index, reset_only) ||                                           \
			     DT_INST_ENUM_IDX(index, pvd_action) == PVD_ACTION_RESET,              \
		     "When reset-only is set, pvd-action must be reset");                          \
                                                                                                   \
	COND_CODE_1(DT_INST_NODE_HAS_PROP(index, interrupts), \
		    (static void pvd_renesas_rx_isr_##index(const void *unused) \
		     { \
				uint32_t previous_irq = g_current_isr_number; \
			     \
				ARG_UNUSED(unused); \
				g_current_isr_number = DT_INST_IRQ(index, irq); \
				pvd_pvd_isr(); \
				g_current_isr_number = previous_irq; \
		     }), \
		    ())                                    \
                                                                                                   \
	static void pvd_renesas_rx_irq_config_func_##index(void)                                   \
	{                                                                                          \
		PVD_RENESAS_RX_IRQ_INIT_FUNC_DEFINE(index)                                         \
	}                                                                                          \
                                                                                                   \
	static const struct pvd_renesas_rx_config pvd_renesas_rx_config_##index = {                \
		.reset_only = DT_INST_PROP(index, reset_only),                                     \
		.action = DT_INST_ENUM_IDX(index, pvd_action),                                     \
		.irq_config_func = pvd_renesas_rx_irq_config_func_##index,                         \
	};                                                                                         \
                                                                                                   \
	static struct pvd_renesas_rx_data pvd_renesas_rx_data_##index = {                          \
		.pvd_config =                                                                      \
			{                                                                          \
				.monitor_number = DT_INST_PROP(index, channel),                    \
				.voltage_threshold = DT_INST_PROP(index, voltage_level),           \
				.detection_response = VOLTAGE_DETECTION_RESPONSE_NONE,             \
				.voltage_slope = DT_INST_ENUM_IDX(index, pvd_trigger),             \
				.negation_delay = DT_INST_PROP(index, reset_negation_timing),      \
				.sample_clock_divisor = DIGITAL_FILTER_GET(index),                 \
				.irq = IRQ_PARAMETER(index),                                       \
				.monitor_ipl = IPL_PARAMETER(index),                               \
				.p_callback = rx_pvd_callback,                                     \
				.p_context = (void *)DEVICE_DT_INST_GET(index),                    \
				.p_extend = NULL,                                                  \
			},                                                                         \
		.flags = ATOMIC_INIT(0),                                                           \
		.user_cb = NULL,                                                                   \
	};                                                                                         \
                                                                                                   \
	DEVICE_DT_INST_DEFINE(index, pvd_renesas_rx_init, NULL, &pvd_renesas_rx_data_##index,      \
			      &pvd_renesas_rx_config_##index, PRE_KERNEL_1,                        \
			      CONFIG_COMPARATOR_INIT_PRIORITY, &pvd_renesas_rx_api);

DT_INST_FOREACH_STATUS_OKAY(PVD_RENESAS_RX_INIT)
