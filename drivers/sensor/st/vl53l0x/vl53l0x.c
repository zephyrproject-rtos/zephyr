/* vl53l0x.c - Driver for ST VL53L0X time of flight sensor */

#define DT_DRV_COMPAT st_vl53l0x

/*
 * Copyright (c) 2017 STMicroelectronics
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <errno.h>

#include <zephyr/kernel.h>
#include <zephyr/drivers/i2c.h>
#include <zephyr/drivers/sensor.h>
#include <zephyr/init.h>
#include <zephyr/drivers/gpio.h>
#include <zephyr/pm/device.h>
#include <zephyr/sys/__assert.h>
#include <zephyr/types.h>
#include <zephyr/device.h>
#include <zephyr/logging/log.h>
#include <zephyr/drivers/sensor/vl53l0x.h>

#include "vl53l0x_api.h"
#include "vl53l0x_platform.h"

LOG_MODULE_REGISTER(VL53L0X, CONFIG_SENSOR_LOG_LEVEL);

#define VL53L0X_FIXPOINT1616_SCALE_FACTOR (65536)
#define VL53L0X_SENSOR_CHANNEL_VAL2_FACTOR (1000000)

/* All the values used in this driver are coming from ST datasheet and examples.
 * It can be found here:
 *   https://www.st.com/en/embedded-software/stsw-img005.html
 * There are also examples of use in the L4 cube FW:
 *   https://www.st.com/en/embedded-software/stm32cubel4.html
 */
#define VL53L0X_INITIAL_ADDR                    0x29
#define VL53L0X_REG_WHO_AM_I                    0xC0
#define VL53L0X_CHIP_ID                         0xEEAA
#define VL53L0X_SETUP_SIGNAL_LIMIT              (0.1 * 65536)
#define VL53L0X_SETUP_SIGMA_LIMIT               (60 * 65536)
#define VL53L0X_SETUP_MAX_TIME_FOR_RANGING      33000U
#define VL53L0X_SETUP_PRE_RANGE_VCSEL_PERIOD    18
#define VL53L0X_SETUP_FINAL_RANGE_VCSEL_PERIOD  14

/* tBOOT (1.2ms max.) VL53L0X firmware boot period */
#define T_BOOT K_USEC(1200)

#define VL53L0X_INT_TIMEOUT_MS ((VL53L0X_SETUP_MAX_TIME_FOR_RANGING / USEC_PER_MSEC) + 20U)

struct vl53l0x_config {
	struct i2c_dt_spec i2c;
	struct gpio_dt_spec xshut;
	struct gpio_dt_spec gpio1;
};

struct vl53l0x_data {
	bool started;
	VL53L0X_Dev_t vl53l0x;
	VL53L0X_RangingMeasurementData_t RangingMeasurementData;
	struct gpio_callback gpio_cb;
	struct k_sem ready;
};

static void vl53l0x_gpio_callback(const struct device *port, struct gpio_callback *cb,
				  uint32_t pins)
{
	struct vl53l0x_data *drv_data = CONTAINER_OF(cb, struct vl53l0x_data, gpio_cb);

	ARG_UNUSED(port);
	ARG_UNUSED(pins);

	k_sem_give(&drv_data->ready);
}

static int vl53l0x_init_interrupt(const struct device *dev)
{
	const struct vl53l0x_config *const config = dev->config;
	struct vl53l0x_data *drv_data = dev->data;
	int ret;

	k_sem_init(&drv_data->ready, 0, 1);

	if (config->gpio1.port == NULL) {
		return 0;
	}

	if (!gpio_is_ready_dt(&config->gpio1)) {
		LOG_ERR_DEVICE_NOT_READY(config->gpio1.port);
		return -ENODEV;
	}

	ret = gpio_pin_configure_dt(&config->gpio1, GPIO_INPUT | GPIO_PULL_UP);
	if (ret < 0) {
		LOG_ERR("[%s] Unable to configure GPIO1: %d", dev->name, ret);
		return -EIO;
	}

	gpio_init_callback(&drv_data->gpio_cb, vl53l0x_gpio_callback, BIT(config->gpio1.pin));

	return gpio_add_callback_dt(&config->gpio1, &drv_data->gpio_cb);
}

static int vl53l0x_setup_interrupt(const struct device *dev)
{
	struct vl53l0x_data *drv_data = dev->data;
	VL53L0X_Error ret;

	ret = VL53L0X_SetGpioConfig(&drv_data->vl53l0x, 0, VL53L0X_DEVICEMODE_SINGLE_RANGING,
				    VL53L0X_GPIOFUNCTIONALITY_NEW_MEASURE_READY,
				    VL53L0X_INTERRUPTPOLARITY_LOW);
	if (ret != VL53L0X_ERROR_NONE) {
		LOG_ERR("[%s] VL53L0X_SetGpioConfig failed (%d)", dev->name, ret);
		return -EIO;
	}

	ret = VL53L0X_ClearInterruptMask(&drv_data->vl53l0x, 0);
	if (ret != VL53L0X_ERROR_NONE) {
		LOG_ERR("[%s] VL53L0X_ClearInterruptMask failed (%d)", dev->name, ret);
		return -EIO;
	}

	return 0;
}

static int vl53l0x_measure_interrupt(const struct device *dev)
{
	const struct vl53l0x_config *const config = dev->config;
	struct vl53l0x_data *drv_data = dev->data;
	VL53L0X_Error ret;
	int r;

	k_sem_reset(&drv_data->ready);

	ret = VL53L0X_ClearInterruptMask(&drv_data->vl53l0x, 0);
	if (ret != VL53L0X_ERROR_NONE) {
		LOG_ERR("[%s] VL53L0X_ClearInterruptMask failed (%d)", dev->name, ret);
		return -EIO;
	}

	r = gpio_pin_interrupt_configure_dt(&config->gpio1, GPIO_INT_EDGE_TO_ACTIVE);
	if (r < 0) {
		LOG_ERR("[%s] Unable to arm GPIO1: %d", dev->name, r);
		return r;
	}

	ret = VL53L0X_StartMeasurement(&drv_data->vl53l0x);
	if (ret != VL53L0X_ERROR_NONE) {
		LOG_ERR("[%s] VL53L0X_StartMeasurement failed (%d)", dev->name, ret);
		r = -EIO;
		goto disarm;
	}

	if (k_sem_take(&drv_data->ready, K_MSEC(VL53L0X_INT_TIMEOUT_MS)) != 0) {
		LOG_ERR("[%s] GPIO1 stayed high for %u ms", dev->name, VL53L0X_INT_TIMEOUT_MS);
		r = -EIO;
		goto disarm;
	}

	ret = VL53L0X_GetRangingMeasurementData(&drv_data->vl53l0x,
						&drv_data->RangingMeasurementData);
	if (ret != VL53L0X_ERROR_NONE) {
		LOG_ERR("[%s] VL53L0X_GetRangingMeasurementData failed (%d)", dev->name, ret);
		r = -EIO;
		goto disarm;
	}

	ret = VL53L0X_ClearInterruptMask(&drv_data->vl53l0x, 0);
	if (ret != VL53L0X_ERROR_NONE) {
		LOG_ERR("[%s] VL53L0X_ClearInterruptMask failed (%d)", dev->name, ret);
		r = -EIO;
	}

disarm:
	gpio_pin_interrupt_configure_dt(&config->gpio1, GPIO_INT_DISABLE);
	return r;
}

static int vl53l0x_setup_single_shot(const struct device *dev)
{
	struct vl53l0x_data *drv_data = dev->data;
	int ret;
	uint8_t VhvSettings;
	uint8_t PhaseCal;
	uint32_t refSpadCount;
	uint8_t isApertureSpads;

	ret = VL53L0X_StaticInit(&drv_data->vl53l0x);
	if (ret) {
		LOG_ERR("[%s] VL53L0X_StaticInit failed",
			dev->name);
		goto exit;
	}

	ret = VL53L0X_PerformRefCalibration(&drv_data->vl53l0x,
					    &VhvSettings,
					    &PhaseCal);
	if (ret) {
		LOG_ERR("[%s] VL53L0X_PerformRefCalibration failed",
			dev->name);
		goto exit;
	}

	ret = VL53L0X_PerformRefSpadManagement(&drv_data->vl53l0x,
					       &refSpadCount,
					       &isApertureSpads);
	if (ret) {
		LOG_ERR("[%s] VL53L0X_PerformRefSpadManagement failed",
			dev->name);
		goto exit;
	}

	ret = VL53L0X_SetDeviceMode(&drv_data->vl53l0x,
				    VL53L0X_DEVICEMODE_SINGLE_RANGING);
	if (ret) {
		LOG_ERR("[%s] VL53L0X_SetDeviceMode failed",
			dev->name);
		goto exit;
	}

	ret = VL53L0X_SetLimitCheckEnable(&drv_data->vl53l0x,
					  VL53L0X_CHECKENABLE_SIGMA_FINAL_RANGE,
					  1);
	if (ret) {
		LOG_ERR("[%s] VL53L0X_SetLimitCheckEnable sigma failed",
			dev->name);
		goto exit;
	}

	ret = VL53L0X_SetLimitCheckEnable(&drv_data->vl53l0x,
					  VL53L0X_CHECKENABLE_SIGNAL_RATE_FINAL_RANGE,
					  1);
	if (ret) {
		LOG_ERR("[%s] VL53L0X_SetLimitCheckEnable signal rate failed",
			dev->name);
		goto exit;
	}

	ret = VL53L0X_SetLimitCheckValue(&drv_data->vl53l0x,
					 VL53L0X_CHECKENABLE_SIGNAL_RATE_FINAL_RANGE,
					 VL53L0X_SETUP_SIGNAL_LIMIT);

	if (ret) {
		LOG_ERR("[%s] VL53L0X_SetLimitCheckValue signal rate failed",
			dev->name);
		goto exit;
	}

	ret = VL53L0X_SetLimitCheckValue(&drv_data->vl53l0x,
					 VL53L0X_CHECKENABLE_SIGMA_FINAL_RANGE,
					 VL53L0X_SETUP_SIGMA_LIMIT);
	if (ret) {
		LOG_ERR("[%s] VL53L0X_SetLimitCheckValue sigma failed",
			dev->name);
		goto exit;
	}

	ret = VL53L0X_SetMeasurementTimingBudgetMicroSeconds(&drv_data->vl53l0x,
							     VL53L0X_SETUP_MAX_TIME_FOR_RANGING);
	if (ret) {
		LOG_ERR("[%s] VL53L0X_SetMeasurementTimingBudgetMicroSeconds failed",
			dev->name);
		goto exit;
	}

	ret = VL53L0X_SetVcselPulsePeriod(&drv_data->vl53l0x,
					  VL53L0X_VCSEL_PERIOD_PRE_RANGE,
					  VL53L0X_SETUP_PRE_RANGE_VCSEL_PERIOD);
	if (ret) {
		LOG_ERR("[%s] VL53L0X_SetVcselPulsePeriod pre range failed",
			dev->name);
		goto exit;
	}

	ret = VL53L0X_SetVcselPulsePeriod(&drv_data->vl53l0x,
					  VL53L0X_VCSEL_PERIOD_FINAL_RANGE,
					  VL53L0X_SETUP_FINAL_RANGE_VCSEL_PERIOD);
	if (ret) {
		LOG_ERR("[%s] VL53L0X_SetVcselPulsePeriod final range failed",
			dev->name);
		goto exit;
	}

exit:
	return ret;
}

static int vl53l0x_start(const struct device *dev)
{
	const struct vl53l0x_config *const config = dev->config;
	struct vl53l0x_data *drv_data = dev->data;
	int r;
	VL53L0X_Error ret;
	uint16_t vl53l0x_id = 0U;
	VL53L0X_DeviceInfo_t vl53l0x_dev_info = { 0 };

	LOG_DBG("[%s] Starting", dev->name);

	if (config->xshut.port) {
		r = gpio_pin_configure_dt(&config->xshut, GPIO_OUTPUT_INACTIVE);
		if (r < 0) {
			LOG_ERR("[%s] Unable to deactivate XSHUT: %d",
				dev->name, r);
			return -EIO;
		}
		k_sleep(T_BOOT);
	}

#ifdef CONFIG_VL53L0X_RECONFIGURE_ADDRESS
	if (config->i2c.addr != VL53L0X_INITIAL_ADDR) {
		ret = VL53L0X_SetDeviceAddress(&drv_data->vl53l0x, 2 * config->i2c.addr);
		if (ret != 0) {
			LOG_ERR("[%s] Unable to reconfigure I2C address",
				dev->name);
			return -EIO;
		}

		drv_data->vl53l0x.I2cDevAddr = config->i2c.addr;
		LOG_DBG("[%s] I2C address reconfigured", dev->name);
		k_sleep(T_BOOT);
	}
#endif

	ret = VL53L0X_GetDeviceInfo(&drv_data->vl53l0x, &vl53l0x_dev_info);
	if (ret < 0) {
		LOG_ERR("[%s] Could not get info from device.", dev->name);
		return -ENODEV;
	}

	LOG_DBG("[%s] VL53L0X_GetDeviceInfo = %d", dev->name, ret);
	LOG_DBG("   Device Name : %s", vl53l0x_dev_info.Name);
	LOG_DBG("   Device Type : %s", vl53l0x_dev_info.Type);
	LOG_DBG("   Device ID : %s", vl53l0x_dev_info.ProductId);
	LOG_DBG("   ProductRevisionMajor : %d",
		vl53l0x_dev_info.ProductRevisionMajor);
	LOG_DBG("   ProductRevisionMinor : %d",
		vl53l0x_dev_info.ProductRevisionMinor);

	ret = VL53L0X_RdWord(&drv_data->vl53l0x,
			     VL53L0X_REG_WHO_AM_I,
			     &vl53l0x_id);
	if ((ret < 0) || (vl53l0x_id != VL53L0X_CHIP_ID)) {
		LOG_ERR("[%s] Issue on device identification", dev->name);
		return -ENOTSUP;
	}

	/* sensor init */
	ret = VL53L0X_DataInit(&drv_data->vl53l0x);
	if (ret < 0) {
		LOG_ERR("[%s] VL53L0X_DataInit return error (%d)",
			dev->name, ret);
		return -ENOTSUP;
	}

	ret = vl53l0x_setup_single_shot(dev);
	if (ret < 0) {
		return -ENOTSUP;
	}

	if (config->gpio1.port != NULL) {
		r = vl53l0x_setup_interrupt(dev);
		if (r < 0) {
			return r;
		}
	}

	drv_data->started = true;
	LOG_DBG("[%s] Started", dev->name);
	return 0;
}

static int vl53l0x_sample_fetch(const struct device *dev,
				enum sensor_channel chan)
{
	struct vl53l0x_data *drv_data = dev->data;
	const struct vl53l0x_config *const config = dev->config;
	VL53L0X_Error ret;
	int r;

	__ASSERT_NO_MSG((chan == SENSOR_CHAN_ALL)
			|| (chan == SENSOR_CHAN_DISTANCE)
			|| (chan == SENSOR_CHAN_PROX));

	if (!drv_data->started) {
		r = vl53l0x_start(dev);
		if (r < 0) {
			return r;
		}
	}

	if (config->gpio1.port != NULL) {
		return vl53l0x_measure_interrupt(dev);
	}

	ret = VL53L0X_PerformSingleRangingMeasurement(&drv_data->vl53l0x,
						      &drv_data->RangingMeasurementData);
	if (ret < 0) {
		LOG_ERR("[%s] Could not perform measurement (error=%d)",
			dev->name, ret);
		return -EINVAL;
	}

	return 0;
}


static int vl53l0x_channel_get(const struct device *dev,
			       enum sensor_channel chan,
			       struct sensor_value *val)
{
	struct vl53l0x_data *drv_data = dev->data;
	int ret = 0;

	if (chan == SENSOR_CHAN_PROX) {
		if (drv_data->RangingMeasurementData.RangeMilliMeter <=
		    CONFIG_VL53L0X_PROXIMITY_THRESHOLD) {
			val->val1 = 1;
		} else {
			val->val1 = 0;
		}
		val->val2 = 0;
	} else if (chan == SENSOR_CHAN_DISTANCE) {
		ret = sensor_value_from_milli(val,
					      drv_data->RangingMeasurementData.RangeMilliMeter);
	} else if ((enum sensor_channel_vl53l0x)chan ==
			SENSOR_CHAN_VL53L0X_EFFECTIVE_SPAD_RTN_COUNT) {
		val->val1 = drv_data->RangingMeasurementData.EffectiveSpadRtnCount / 256;
		val->val2 = 0;
	} else if ((enum sensor_channel_vl53l0x)chan == SENSOR_CHAN_VL53L0X_AMBIENT_RATE_RTN_CPS) {
		val->val1 = (drv_data->RangingMeasurementData.AmbientRateRtnMegaCps >> 16) +
			(((drv_data->RangingMeasurementData.AmbientRateRtnMegaCps & 0xFFFF) *
			  VL53L0X_SENSOR_CHANNEL_VAL2_FACTOR) / VL53L0X_FIXPOINT1616_SCALE_FACTOR);
		val->val2 = 0;
	} else if ((enum sensor_channel_vl53l0x)chan == SENSOR_CHAN_VL53L0X_SIGNAL_RATE_RTN_CPS) {
		val->val1 = (drv_data->RangingMeasurementData.SignalRateRtnMegaCps >> 16) +
			(((drv_data->RangingMeasurementData.SignalRateRtnMegaCps & 0xFFFF) *
			  VL53L0X_SENSOR_CHANNEL_VAL2_FACTOR) / VL53L0X_FIXPOINT1616_SCALE_FACTOR);
		val->val2 = 0;
	} else if ((enum sensor_channel_vl53l0x)chan == SENSOR_CHAN_VL53L0X_RANGE_DMAX) {
		ret = sensor_value_from_milli(val,
					      drv_data->RangingMeasurementData.RangeDMaxMilliMeter);
	} else if ((enum sensor_channel_vl53l0x)chan == SENSOR_CHAN_VL53L0X_RANGE_STATUS) {
		val->val1 = drv_data->RangingMeasurementData.RangeStatus;
		val->val2 = 0;
	} else {
		ret = -ENOTSUP;
	}

	return ret;
}

static DEVICE_API(sensor, vl53l0x_api_funcs) = {
	.sample_fetch = vl53l0x_sample_fetch,
	.channel_get = vl53l0x_channel_get,
};

static int vl53l0x_init(const struct device *dev)
{
	int r;
	struct vl53l0x_data *drv_data = dev->data;
	const struct vl53l0x_config *const config = dev->config;

	/* Initialize the HAL peripheral with the default sensor address,
	 * ie. the address on power up
	 */
	drv_data->vl53l0x.I2cDevAddr = VL53L0X_INITIAL_ADDR;
	drv_data->vl53l0x.i2c = config->i2c.bus;

	r = vl53l0x_init_interrupt(dev);
	if (r < 0) {
		return r;
	}

#if defined(CONFIG_VL53L0X_RECONFIGURE_ADDRESS) || defined(CONFIG_PM_DEVICE)
	if (config->xshut.port == NULL) {
		LOG_ERR("[%s] Missing XSHUT gpio spec", dev->name);
		return -ENOTSUP;
	}
#endif

#ifdef CONFIG_VL53L0X_RECONFIGURE_ADDRESS
	/*
	 * Shutdown all vl53l0x sensors so at each sensor's 1st fetch call
	 * they can be enabled one at a time and programmed with their address.
	 */
	r = gpio_pin_configure_dt(&config->xshut, GPIO_OUTPUT_ACTIVE);
	if (r < 0) {
		LOG_ERR("[%s] Unable to shutdown sensor", dev->name);
		return -EIO;
	}
	LOG_DBG("[%s] Shutdown", dev->name);
#else
	if (config->i2c.addr != VL53L0X_INITIAL_ADDR) {
		LOG_ERR("[%s] Invalid device address (should be 0x%X or "
			"CONFIG_VL53L0X_RECONFIGURE_ADDRESS should be enabled)",
			dev->name, VL53L0X_INITIAL_ADDR);
		return -ENOTSUP;
	}

	r = vl53l0x_start(dev);
	if (r) {
		return r;
	}
#endif

	LOG_DBG("[%s] Initialized", dev->name);
	return 0;
}

#ifdef CONFIG_PM_DEVICE
static int vl53l0x_pm_action(const struct device *dev,
			     enum pm_device_action action)
{
	const struct vl53l0x_config *const config = dev->config;
	int ret;

	switch (action) {
	case PM_DEVICE_ACTION_RESUME:
		ret = vl53l0x_init(dev);
		if (ret != 0) {
			LOG_ERR("resume init: %d", ret);
		}
		break;
	case PM_DEVICE_ACTION_SUSPEND:
		/* HW Standby */
		ret = gpio_pin_set_dt(&config->xshut, 1);
		if (ret < 0) {
			LOG_ERR("[%s] XSHUT pin active", dev->name);
		}
		break;
	default:
		ret = -ENOTSUP;
		break;
	}

	return ret;
}
#endif

#define VL53L0X_INIT(inst)						 \
	static const struct vl53l0x_config vl53l0x_##inst##_config = {	 \
		.i2c = I2C_DT_SPEC_INST_GET(inst),			 \
		.xshut = GPIO_DT_SPEC_INST_GET_OR(inst, xshut_gpios, {}), \
		.gpio1 = GPIO_DT_SPEC_INST_GET_OR(inst, int_gpios, {}),  \
	};								 \
									 \
	static struct vl53l0x_data vl53l0x_##inst##_driver;		 \
									 \
	PM_DEVICE_DT_INST_DEFINE(inst, vl53l0x_pm_action);		 \
									 \
	SENSOR_DEVICE_DT_INST_DEFINE(inst, vl53l0x_init,		 \
			      PM_DEVICE_DT_INST_GET(inst),		 \
			      &vl53l0x_##inst##_driver,			 \
			      &vl53l0x_##inst##_config,			 \
			      POST_KERNEL,				 \
			      CONFIG_SENSOR_INIT_PRIORITY,		 \
			      &vl53l0x_api_funcs);

DT_INST_FOREACH_STATUS_OKAY(VL53L0X_INIT)
