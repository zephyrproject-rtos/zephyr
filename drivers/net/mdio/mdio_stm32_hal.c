/*
 * Copyright (c) 2024 BayLibre, SAS
 * Copyright (c) 2024 Analog Devices Inc.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <stdint.h>
#include <errno.h>
#include <zephyr/device.h>
#include <zephyr/kernel.h>
#include <zephyr/drivers/clock_control.h>
#include <zephyr/drivers/clock_control/stm32_clock_control.h>
#include <zephyr/drivers/mdio.h>
#include <zephyr/net/ethernet.h>
#include <zephyr/net/mdio.h>

#ifdef CONFIG_PINCTRL
#include <zephyr/drivers/pinctrl.h>
#endif

#include "../ethernet/eth_stm32_hal_priv.h"

#include <zephyr/logging/log.h>
LOG_MODULE_REGISTER(mdio_stm32_hal, CONFIG_MDIO_LOG_LEVEL);

#define DT_DRV_COMPAT snps_dwmac_mdio

#define MDIO_STM32_PINCTRL_ENABLED DT_ANY_INST_HAS_PROP_STATUS_OKAY(pinctrl_0)

#define MDIO_STM32_REG_VALUE_MASK	GENMASK(15, 0)

struct mdio_stm32_data {
	struct k_mutex mutex;
};

struct mdio_stm32_config {
	const struct device *ethernet_dev;
#if MDIO_STM32_PINCTRL_ENABLED
	const struct pinctrl_dev_config *pincfg;
#endif
};

static int mdio_stm32_read(const struct device *dev, uint8_t prtad,
			   uint8_t regad, uint16_t *data)
{
	DEVICE_DT_INST_ASSUME_ANY(dev);

	struct mdio_stm32_data *const dev_data = dev->data;
	const struct mdio_stm32_config *const config = dev->config;
	struct eth_stm32_hal_dev_data *eth_dev_data = config->ethernet_dev->data;
	ETH_HandleTypeDef *heth = &eth_dev_data->heth;
	HAL_StatusTypeDef ret;
	uint32_t read;

	k_mutex_lock(&dev_data->mutex, K_FOREVER);

#ifdef CONFIG_ETH_STM32_HAL_API_V2
	ret = HAL_ETH_ReadPHYRegister(heth, prtad, regad, &read);
#else
	heth->Init.PhyAddress = prtad;

	ret = HAL_ETH_ReadPHYRegister(heth, regad, &read);
#endif

	k_mutex_unlock(&dev_data->mutex);

	if (ret != HAL_OK) {
		return -EIO;
	}

	*data = read & MDIO_STM32_REG_VALUE_MASK;

	return 0;
}

static int mdio_stm32_write(const struct device *dev, uint8_t prtad,
			    uint8_t regad, uint16_t data)
{
	DEVICE_DT_INST_ASSUME_ANY(dev);

	struct mdio_stm32_data *const dev_data = dev->data;
	const struct mdio_stm32_config *const config = dev->config;
	struct eth_stm32_hal_dev_data *eth_dev_data = config->ethernet_dev->data;
	ETH_HandleTypeDef *heth = &eth_dev_data->heth;
	HAL_StatusTypeDef ret;

	k_mutex_lock(&dev_data->mutex, K_FOREVER);

#ifdef CONFIG_ETH_STM32_HAL_API_V2
	ret = HAL_ETH_WritePHYRegister(heth, prtad, regad, data);
#else
	heth->Init.PhyAddress = prtad;

	ret = HAL_ETH_WritePHYRegister(heth, regad, data);
#endif

	k_mutex_unlock(&dev_data->mutex);

	if (ret != HAL_OK) {
		return -EIO;
	}

	return 0;
}

static int mdio_stm32_init(const struct device *dev)
{
	DEVICE_DT_INST_ASSUME_ANY(dev);

	struct mdio_stm32_data *const dev_data = dev->data;

#if MDIO_STM32_PINCTRL_ENABLED
	const struct mdio_stm32_config *const config = dev->config;

	if (config->pincfg != NULL) {
		int ret = pinctrl_apply_state(config->pincfg, PINCTRL_STATE_DEFAULT);

		if (ret < 0) {
			return ret;
		}
	}
#endif /* MDIO_STM32_PINCTRL_ENABLED */

	k_mutex_init(&dev_data->mutex);

	return 0;
}

static DEVICE_API(mdio, mdio_stm32_api) = {
	.read = mdio_stm32_read,
	.write = mdio_stm32_write,
};

#if MDIO_STM32_PINCTRL_ENABLED
#define MDIO_STM32_PINCTRL_DEFINE(inst)                                                            \
	IF_ENABLED(DT_INST_PINCTRL_HAS_NAME(inst, default), (PINCTRL_DT_INST_DEFINE(inst);))

#define MDIO_STM32_PINCTRL_CONFIG(inst)                                                            \
	IF_ENABLED(DT_INST_PINCTRL_HAS_NAME(inst, default),                                       \
		   (.pincfg = PINCTRL_DT_INST_DEV_CONFIG_GET(inst),))
#else
#define MDIO_STM32_PINCTRL_DEFINE(inst)
#define MDIO_STM32_PINCTRL_CONFIG(inst)
#endif

#define MDIO_STM32_HAL_DEVICE(inst)                                                                \
	MDIO_STM32_PINCTRL_DEFINE(inst)                                                            \
                                                                                                   \
	static struct mdio_stm32_data mdio_stm32_data_##inst;                                      \
                                                                                                   \
	static const struct mdio_stm32_config mdio_stm32_config_##inst = {                         \
		.ethernet_dev = DEVICE_DT_GET(DT_INST_PARENT(inst)),                               \
		MDIO_STM32_PINCTRL_CONFIG(inst)                                                    \
	};                                                                                         \
	DEVICE_DT_INST_DEFINE(inst, mdio_stm32_init, NULL, &mdio_stm32_data_##inst,                \
			      &mdio_stm32_config_##inst, POST_KERNEL, CONFIG_MDIO_INIT_PRIORITY,   \
			      &mdio_stm32_api);

DT_INST_FOREACH_STATUS_OKAY(MDIO_STM32_HAL_DEVICE)
