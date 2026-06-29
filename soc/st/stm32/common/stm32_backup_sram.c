/*
 * Copyright (c) 2021 Teslabs Engineering S.L.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#define DT_DRV_COMPAT st_stm32_backup_sram

#include <zephyr/device.h>
#include <zephyr/drivers/clock_control/stm32_clock_control.h>
#include <zephyr/logging/log.h>

#include <stm32_ll_pwr.h>

#include <stm32_backup_domain.h>

static inline void ll_pwr_enable_backup_regulator(void)
{
#if defined(CONFIG_STM32_HAL2)
	LL_PWR_EnableBackupRegulator();
#elif defined(CONFIG_SOC_SERIES_STM32N6X)
	LL_PWR_EnableBkpSRAMSBRetention();
#else /* CONFIG_STM32_HAL2 */
	LL_PWR_EnableBkUpRegulator();
#endif /* CONFIG_STM32_HAL2 */
}

static inline uint32_t ll_pwr_is_enabled_backup_regulator(void)
{
#if defined(CONFIG_STM32_HAL2)
	return LL_PWR_IsEnabledBackupRegulator();
#elif defined(CONFIG_SOC_SERIES_STM32N6X)
	return LL_PWR_IsEnabledBkpSRAMSBRetention();
#else /* CONFIG_STM32_HAL2 */
	return LL_PWR_IsEnabledBkUpRegulator();
#endif /* CONFIG_STM32_HAL2 */
}

LOG_MODULE_REGISTER(stm32_backup_sram, CONFIG_SOC_LOG_LEVEL);

struct stm32_backup_sram_config {
	struct stm32_pclken pclken;
};

static int stm32_backup_sram_init(const struct device *dev)
{
	const struct stm32_backup_sram_config *config = dev->config;

	int ret;

	/* enable clock for subsystem */
	const struct device *const clk = DEVICE_DT_GET(STM32_CLOCK_CONTROL_NODE);

	if (!device_is_ready(clk)) {
		LOG_ERR("clock control device not ready");
		return -ENODEV;
	}

	ret = clock_control_on(clk, (clock_control_subsys_t)&config->pclken);
	if (ret < 0) {
		LOG_ERR("Could not initialize backup SRAM clock (%d)", ret);
		return ret;
	}

	/* Add a refcount to backup domain access and never remove it */
	stm32_backup_domain_enable_access();

#if defined(CONFIG_SOC_SERIES_STM32U5X)
	/*
	 * On STM32U5 series, backup RAM retention can only be enabled
	 * when the LDO is selected as voltage regulator. However, the
	 * SMPS regulator may have been selected by the time this code
	 * executes, which results in a deadlock. To avoid this, the
	 * SoC initialization code is modified to enable the regulator
	 * on our behalf, before switching regulators - don't try to
	 * enable the regulator again.
	 */
#else
	/* enable backup sram regulator (required to retain backup SRAM content
	 * while in standby or VBAT modes).
	 */
	ll_pwr_enable_backup_regulator();
	while (!ll_pwr_is_enabled_backup_regulator()) {
	}
#endif

	return 0;
}

static const struct stm32_backup_sram_config config = {
	.pclken = STM32_DT_INST_CLOCK_INFO(0),
};

DEVICE_DT_INST_DEFINE(0, stm32_backup_sram_init, NULL, NULL, &config,
		      PRE_KERNEL_1, CONFIG_STM32_BACKUP_SRAM_INIT_PRIORITY, NULL);
