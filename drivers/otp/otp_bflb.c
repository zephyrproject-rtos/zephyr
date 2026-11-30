/*
 * Copyright (c) 2025-2026 MASSDRIVER EI (massdriver.space)
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#ifdef CONFIG_DT_HAS_QCOM_QCR373_EFUSE_ENABLED
/* Read-only calibration access until the full QCR373 eFuse driver is available. */
#define DT_DRV_COMPAT qcom_qcr373_efuse
#else
#define DT_DRV_COMPAT bflb_efuse
#endif

#include <zephyr/drivers/otp.h>
#include <zephyr/kernel.h>

#include <zephyr/logging/log.h>
LOG_MODULE_REGISTER(efuse_bflb, CONFIG_OTP_LOG_LEVEL);

#ifdef CONFIG_DT_HAS_QCOM_QCR373_EFUSE_ENABLED
#include <qcr373_ef_ctrl.h>
BUILD_ASSERT(DT_INST_REG_SIZE(0) >= EF_CTRL_EF_IF_CTRL_1_OFFSET + sizeof(uint32_t));
#else
#include <bflb_soc.h>
#include <hbn_reg.h>
#include <ef_ctrl_reg.h>
#include <extra_defines.h>
#include <zephyr/drivers/clock_control/clock_control_bflb_common.h>
#endif

struct efuse_bflb_data {
	uint8_t cache[DT_INST_PROP(0, size)];
	bool cached;
};

struct efuse_bflb_config {
	uintptr_t addr;
	size_t size;
};

#ifdef CONFIG_DT_HAS_QCOM_QCR373_EFUSE_ENABLED
static void efuse_qcr373_delay_us(uint32_t us)
{
	const uintptr_t mtime = DT_REG_ADDR_BY_NAME(DT_NODELABEL(mtimer), mtime);
	uint32_t start = sys_read32(mtime);

	BUILD_ASSERT(DT_PROP(DT_PATH(cpus), timebase_frequency) == 1000000U);
	/* The first timer tick may be partial. Wait for us full ticks. */
	do {
		__asm__ volatile ("nop");
	} while (sys_read32(mtime) - start <= us);
}
#else
static void efuse_bflb_clock_delay_32M_ms(uint32_t ms)
{
	uint32_t count = 0;

	do {
		__asm__ volatile (".rept 32 ; nop ; .endr");
		count++;
	} while (count < ms);
}
#endif

static uint32_t efuse_bflb_is_pds_busy(const struct device *dev)
{
	uint32_t tmp;
	const struct efuse_bflb_config *config = dev->config;

	tmp = sys_read32(config->addr + EF_CTRL_EF_IF_CTRL_0_OFFSET);
	if (tmp & EF_CTRL_EF_IF_0_BUSY_MSK) {
		return 1;
	}
	return 0;
}

/* /!\ only use when running on 32Mhz Oscillator Clock
 * (system_set_root_clock(0);
 * system_set_root_clock_dividers(0, 0);
 * sys_write32(32 * 1000 * 1000, CORECLOCKREGISTER);)
 * Only Use with IRQs off
 * returns 0 when error
 */
static void efuse_bflb_efuse_read(const struct device *dev)
{
	const struct efuse_bflb_config *config = dev->config;
	uint32_t tmp;
	uint32_t *pefuse_start = (uint32_t *)(config->addr);
	uint32_t timeout = 0;

	do {
#ifdef CONFIG_DT_HAS_QCOM_QCR373_EFUSE_ENABLED
		efuse_qcr373_delay_us(1U);
#else
		efuse_bflb_clock_delay_32M_ms(1);
#endif
		timeout++;
	} while (timeout < EF_CTRL_DFT_TIMEOUT_VAL && efuse_bflb_is_pds_busy(dev) > 0);

	/* do a 'ahb clock' setup */
	tmp =	EF_CTRL_EFUSE_CTRL_PROTECT
		| (EF_CTRL_OP_MODE_AUTO << EF_CTRL_EF_IF_0_MANUAL_EN_POS)
		| (EF_CTRL_PARA_DFT << EF_CTRL_EF_IF_0_CYC_MODIFY_POS)
#if defined(CONFIG_SOC_SERIES_BL60X) || defined(CONFIG_SOC_SERIES_BL70X) || \
	defined(CONFIG_SOC_SERIES_BL70XL)
		| (EF_CTRL_SAHB_CLK << EF_CTRL_EF_CLK_SAHB_DATA_SEL_POS)
#endif
#if defined(CONFIG_SOC_SERIES_BL616CL)
		| (EF_CTRL_EFUSE_CYCLE_PROTECT)
#endif
		| (1 << EF_CTRL_EF_IF_AUTO_RD_EN_POS)
		| (0 << EF_CTRL_EF_IF_POR_DIG_POS)
		| (1 << EF_CTRL_EF_IF_0_INT_CLR_POS)
		| (0 << EF_CTRL_EF_IF_0_RW_POS)
		| (0 << EF_CTRL_EF_IF_0_TRIG_POS);

	sys_write32(tmp, config->addr + EF_CTRL_EF_IF_CTRL_0_OFFSET);
#ifdef CONFIG_DT_HAS_QCOM_QCR373_EFUSE_ENABLED
	efuse_qcr373_delay_us(4U);
#else
	clock_bflb_settle();
#endif

	/* clear PDS cache registry */
	for (uint32_t i = 0; i < config->size / 4; i++) {
		pefuse_start[i] = 0;
	}

	/* Load efuse region0 */
	/* not ahb clock setup */
	tmp =	EF_CTRL_EFUSE_CTRL_PROTECT
		| (EF_CTRL_OP_MODE_AUTO << EF_CTRL_EF_IF_0_MANUAL_EN_POS)
		| (EF_CTRL_PARA_DFT << EF_CTRL_EF_IF_0_CYC_MODIFY_POS)
#if defined(CONFIG_SOC_SERIES_BL60X) || defined(CONFIG_SOC_SERIES_BL70X) || \
	defined(CONFIG_SOC_SERIES_BL70XL)
		| (EF_CTRL_EF_CLK << EF_CTRL_EF_CLK_SAHB_DATA_SEL_POS)
#endif
#if defined(CONFIG_SOC_SERIES_BL616CL)
		| (EF_CTRL_EFUSE_CYCLE_PROTECT)
#endif
		| (1 << EF_CTRL_EF_IF_AUTO_RD_EN_POS)
		| (0 << EF_CTRL_EF_IF_POR_DIG_POS)
		| (1 << EF_CTRL_EF_IF_0_INT_CLR_POS)
		| (0 << EF_CTRL_EF_IF_0_RW_POS)
		| (0 << EF_CTRL_EF_IF_0_TRIG_POS);
	sys_write32(tmp, config->addr + EF_CTRL_EF_IF_CTRL_0_OFFSET);

	/* trigger read */
	tmp =	EF_CTRL_EFUSE_CTRL_PROTECT
		| (EF_CTRL_OP_MODE_AUTO << EF_CTRL_EF_IF_0_MANUAL_EN_POS)
		| (EF_CTRL_PARA_DFT << EF_CTRL_EF_IF_0_CYC_MODIFY_POS)
#if defined(CONFIG_SOC_SERIES_BL60X) || defined(CONFIG_SOC_SERIES_BL70X) || \
	defined(CONFIG_SOC_SERIES_BL70XL)
		| (EF_CTRL_EF_CLK << EF_CTRL_EF_CLK_SAHB_DATA_SEL_POS)
#endif
#if defined(CONFIG_SOC_SERIES_BL616CL)
		| (EF_CTRL_EFUSE_CYCLE_PROTECT)
#endif
		| (1 << EF_CTRL_EF_IF_AUTO_RD_EN_POS)
		| (0 << EF_CTRL_EF_IF_POR_DIG_POS)
		| (1 << EF_CTRL_EF_IF_0_INT_CLR_POS)
		| (0 << EF_CTRL_EF_IF_0_RW_POS)
		| (1 << EF_CTRL_EF_IF_0_TRIG_POS);
	sys_write32(tmp, config->addr + EF_CTRL_EF_IF_CTRL_0_OFFSET);
#ifdef CONFIG_DT_HAS_QCOM_QCR373_EFUSE_ENABLED
	efuse_qcr373_delay_us(10U);
#else
	efuse_bflb_clock_delay_32M_ms(5);
#endif

	/* wait for read to complete */
	do {
#ifdef CONFIG_DT_HAS_QCOM_QCR373_EFUSE_ENABLED
		efuse_qcr373_delay_us(1U);
#else
		efuse_bflb_clock_delay_32M_ms(1);
#endif
		tmp = sys_read32(config->addr + EF_CTRL_EF_IF_CTRL_0_OFFSET);
	} while ((tmp & EF_CTRL_EF_IF_0_BUSY_MSK) ||
		!(tmp & EF_CTRL_EF_IF_0_AUTOLOAD_DONE_MSK));

	/* do a 'ahb clock' setup */
	tmp =	EF_CTRL_EFUSE_CTRL_PROTECT
		| (EF_CTRL_OP_MODE_AUTO << EF_CTRL_EF_IF_0_MANUAL_EN_POS)
		| (EF_CTRL_PARA_DFT << EF_CTRL_EF_IF_0_CYC_MODIFY_POS)
#if defined(CONFIG_SOC_SERIES_BL60X) || defined(CONFIG_SOC_SERIES_BL70X) || \
	defined(CONFIG_SOC_SERIES_BL70XL)
		| (EF_CTRL_SAHB_CLK << EF_CTRL_EF_CLK_SAHB_DATA_SEL_POS)
#endif
#if defined(CONFIG_SOC_SERIES_BL616CL)
		| (EF_CTRL_EFUSE_CYCLE_PROTECT)
#endif
		| (1 << EF_CTRL_EF_IF_AUTO_RD_EN_POS)
		| (0 << EF_CTRL_EF_IF_POR_DIG_POS)
		| (1 << EF_CTRL_EF_IF_0_INT_CLR_POS)
		| (0 << EF_CTRL_EF_IF_0_RW_POS)
		| (0 << EF_CTRL_EF_IF_0_TRIG_POS);

	sys_write32(tmp, config->addr + EF_CTRL_EF_IF_CTRL_0_OFFSET);
}

#ifdef CONFIG_DT_HAS_QCOM_QCR373_EFUSE_ENABLED
static void efuse_bflb_efuse_read_r1(const struct device *dev)
{
	const struct efuse_bflb_config *config = dev->config;
	const uintptr_t if0 = config->addr + EF_CTRL_EF_IF_CTRL_0_OFFSET;
	const uintptr_t if1 = config->addr + EF_CTRL_EF_IF_CTRL_1_OFFSET;
	const uint32_t ctrl0 = EF_CTRL_EFUSE_CTRL_PROTECT | EF_CTRL_EF_IF_AUTO_RD_EN_MSK |
			       EF_CTRL_EF_IF_0_INT_CLR_MSK;
	const uint32_t ctrl1 = EF_CTRL_EFUSE_CTRL_PROTECT | EF_CTRL_EF_IF_1_INT_CLR_MSK;
	uint32_t timeout = 0;

	do {
		efuse_qcr373_delay_us(1U);
		timeout++;
	} while (timeout < EF_CTRL_DFT_TIMEOUT_VAL && efuse_bflb_is_pds_busy(dev) > 0);

	/* IF1 shares the AHB clock selection in IF0. */
	sys_write32(ctrl0, if0);
	sys_write32(ctrl1, if1);
	efuse_qcr373_delay_us(4U);

	sys_write32(ctrl0, if0);
	sys_write32(ctrl1, if1);
	sys_write32(ctrl1 | EF_CTRL_EF_IF_1_TRIG_MSK, if1);
	efuse_qcr373_delay_us(10U);

	while (sys_read32(if1) & EF_CTRL_EF_IF_1_BUSY_MSK) {
		efuse_qcr373_delay_us(1U);
	}
	while (!(sys_read32(if0) & EF_CTRL_EF_IF_0_AUTOLOAD_DONE_MSK)) {
		efuse_qcr373_delay_us(1U);
	}

	sys_write32(ctrl0, if0);
	sys_write32(ctrl1, if1);
	timeout = 0;
	do {
		efuse_qcr373_delay_us(1U);
		timeout++;
	} while (timeout < EF_CTRL_DFT_TIMEOUT_VAL && efuse_bflb_is_pds_busy(dev) > 0);
	sys_write32(ctrl0, if0);
	sys_write32(ctrl1, if1);
	efuse_qcr373_delay_us(4U);
}
#endif

static void efuse_bflb_cache(const struct device *dev)
{
	struct efuse_bflb_data *data = dev->data;
	const struct efuse_bflb_config *config = dev->config;
	uint32_t tmp;
#ifndef CONFIG_DT_HAS_QCOM_QCR373_EFUSE_ENABLED
	uint8_t old_clock_root;
#endif
	uint32_t key;

	key = irq_lock();

#ifndef CONFIG_DT_HAS_QCOM_QCR373_EFUSE_ENABLED
	old_clock_root = clock_bflb_get_root_clock();

	clock_bflb_set_root_clock(BFLB_MAIN_CLOCK_RC32M);
	clock_bflb_settle();
#endif

	efuse_bflb_efuse_read(dev);
#ifdef CONFIG_DT_HAS_QCOM_QCR373_EFUSE_ENABLED
	efuse_bflb_efuse_read_r1(dev);
#endif
	/* reads *must* be 32-bits aligned AND does not work with the method memcpy uses */
	for (int i = 0; i < config->size / sizeof(uint32_t); i++) {
		tmp = sys_read32(config->addr + i * 4);
		data->cache[i * sizeof(uint32_t) + 3] = (tmp & 0xFF000000U) >> 24;
		data->cache[i * sizeof(uint32_t) + 2] = (tmp & 0x00FF0000U) >> 16;
		data->cache[i * sizeof(uint32_t) + 1] = (tmp & 0x0000FF00U) >> 8;
		data->cache[i * sizeof(uint32_t) + 0] = (tmp & 0x000000FFU);
	}

#ifndef CONFIG_DT_HAS_QCOM_QCR373_EFUSE_ENABLED
	clock_bflb_set_root_clock(old_clock_root);
	clock_bflb_settle();
#endif
	data->cached = true;

	irq_unlock(key);
}

static int efuse_bflb_read(const struct device *dev, off_t offset, void *out, size_t len)
{
	const struct efuse_bflb_config *config = dev->config;
	struct efuse_bflb_data *data = dev->data;

	if (len == 0) {
		return 0;
	}

	if (out == NULL) {
		return -EINVAL;
	}

	if (offset < 0) {
		return -EINVAL;
	}

	if (offset > config->size || len > config->size || offset + len > config->size) {
		return -EINVAL;
	}

	if (!data->cached) {
		efuse_bflb_cache(dev);
	}

	memcpy(out, &data->cache[offset], len);

	return 0;
}

static DEVICE_API(otp, efuse_bflb_api) = {
	.read = efuse_bflb_read,
};

static const struct efuse_bflb_config efuse_config = {
	.addr = DT_INST_REG_ADDR(0),
	.size = DT_INST_PROP(0, size),
};

static struct efuse_bflb_data efuse_data = {
	.cached = false,
	.cache = {0},
};

#ifdef CONFIG_DT_HAS_QCOM_QCR373_EFUSE_ENABLED
DEVICE_DT_INST_DEFINE(0, NULL, NULL, &efuse_data, &efuse_config, PRE_KERNEL_2,
		      CONFIG_OTP_INIT_PRIORITY, &efuse_bflb_api);
#else
DEVICE_DT_INST_DEFINE(0, NULL, NULL, &efuse_data, &efuse_config, POST_KERNEL,
		      CONFIG_OTP_INIT_PRIORITY, &efuse_bflb_api);
#endif
