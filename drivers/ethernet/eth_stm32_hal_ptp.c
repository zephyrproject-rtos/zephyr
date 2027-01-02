/*
 * Copyright (c) 2017 Erwin Rol <erwin@erwinrol.com>
 * Copyright (c) 2020 Alexander Kozhinov <ak.alexander.kozhinov@gmail.com>
 * Copyright (c) 2021 Carbon Robotics
 * Copyright (c) 2025 STMicroelectronics
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/device.h>
#include <zephyr/drivers/pinctrl.h>
#include <zephyr/drivers/ptp_clock.h>
#include <zephyr/logging/log.h>
#include <zephyr/net/ethernet.h>
#include <soc.h>

#include <stdbool.h>

#include "eth_stm32_hal_priv.h"
#ifdef CONFIG_PTP_CLOCK_STM32_HAL_OUTPUT
#include "dwc_mac/eth_dwmac_flexpps.h"
#endif

#define DT_DRV_COMPAT snps_dwmac_ptp_clock

LOG_MODULE_REGISTER(eth_stm32_hal_ptp, CONFIG_ETHERNET_LOG_LEVEL);

/* The PTP clock's default pin state also routes fixed PPS without FlexPPS. */
#define PTP_CLOCK_STM32_PINCTRL_ENABLED DT_ANY_INST_HAS_PROP_STATUS_OKAY(pinctrl_0)

struct ptp_clock_stm32_config {
	const struct device *eth_dev;
#if PTP_CLOCK_STM32_PINCTRL_ENABLED
	const struct pinctrl_dev_config *pincfg;
#endif
};

#if defined(CONFIG_PTP_CLOCK_STM32_HAL_OUTPUT) && defined(ETH_MACHWF2R_PPSOUTNUM_Msk) &&           \
	defined(ETH_MACPPSCR_PPSCTRL_Msk) && defined(ETH_MACPPSCR_PPSEN0_Msk) &&                   \
	defined(ETH_MACPPSCR_TRGTMODSEL0_Msk) && defined(ETH_MACPPSTTNR_TRGTBUSY0_Msk)
#define ETH_STM32_HAS_FLEX_PPS 1
#else
#define ETH_STM32_HAS_FLEX_PPS 0
#endif

/* Naming of the  ETH PTP Config Status changes depending on the stm32 series */
#if defined(CONFIG_SOC_SERIES_STM32F4X)
#define ETH_STM32_PTP_CONFIGURED     HAL_ETH_PTP_CONFIGURATED
#define ETH_STM32_PTP_NOT_CONFIGURED HAL_ETH_PTP_NOT_CONFIGURATED
#else
#define ETH_STM32_PTP_CONFIGURED HAL_ETH_PTP_CONFIGURED
#define ETH_STM32_PTP_NOT_CONFIGURED HAL_ETH_PTP_NOT_CONFIGURED
#endif /* stm32F7x or sm32F4x */

void HAL_ETH_TxPtpCallback(uint32_t *buff, ETH_TimeStampTypeDef *timestamp)
{
	struct eth_stm32_tx_context *ctx = (struct eth_stm32_tx_context *)buff;

	ctx->pkt->timestamp.second = timestamp->TimeStampHigh;
	ctx->pkt->timestamp.nanosecond = timestamp->TimeStampLow;

	net_if_add_tx_timestamp(ctx->pkt);
}

const struct device *eth_stm32_get_ptp_clock(const struct device *dev,
					     struct net_if *iface __unused)
{
	DEVICE_DT_ASSUME_ANY(dev, st_stm32_ethernet);

	struct eth_stm32_hal_dev_data *dev_data = dev->data;

	return dev_data->ptp_clock;
}

static int ptp_clock_stm32_set(const struct device *dev,
			      struct net_ptp_time *tm)
{
	DEVICE_DT_INST_ASSUME_ANY(dev);

	const struct ptp_clock_stm32_config *cfg = dev->config;
	const struct device *eth_dev = cfg->eth_dev;
	struct eth_stm32_hal_dev_data *eth_dev_data = eth_dev->data;
	ETH_HandleTypeDef *heth = &eth_dev_data->heth;
	unsigned int key;

	key = irq_lock();

#if DT_HAS_COMPAT_STATUS_OKAY(st_stm32h7_ethernet)
	heth->Instance->MACSTSUR = tm->second;
	heth->Instance->MACSTNUR = tm->nanosecond;
	heth->Instance->MACTSCR |= ETH_MACTSCR_TSINIT;
	while (heth->Instance->MACTSCR & ETH_MACTSCR_TSINIT_Msk) {
		/* spin lock */
	}
#else
	heth->Instance->PTPTSHUR = tm->second;
	heth->Instance->PTPTSLUR = tm->nanosecond;
	heth->Instance->PTPTSCR |= ETH_PTPTSCR_TSSTI;
	while (heth->Instance->PTPTSCR & ETH_PTPTSCR_TSSTI_Msk) {
		/* spin lock */
	}
#endif /* DT_HAS_COMPAT_STATUS_OKAY(st_stm32h7_ethernet) */

	irq_unlock(key);

	return 0;
}

static int ptp_clock_stm32_get(const struct device *dev,
			      struct net_ptp_time *tm)
{
	DEVICE_DT_INST_ASSUME_ANY(dev);

	const struct ptp_clock_stm32_config *cfg = dev->config;
	const struct device *eth_dev = cfg->eth_dev;
	struct eth_stm32_hal_dev_data *eth_dev_data = eth_dev->data;
	ETH_HandleTypeDef *heth = &eth_dev_data->heth;
	unsigned int key;
	uint32_t second_2;

	key = irq_lock();

#if DT_HAS_COMPAT_STATUS_OKAY(st_stm32h7_ethernet)
	tm->second = heth->Instance->MACSTSR;
	tm->nanosecond = heth->Instance->MACSTNR;
	second_2 = heth->Instance->MACSTSR;
#else
	tm->second = heth->Instance->PTPTSHR;
	tm->nanosecond = heth->Instance->PTPTSLR;
	second_2 = heth->Instance->PTPTSHR;
#endif /* DT_HAS_COMPAT_STATUS_OKAY(st_stm32h7_ethernet) */

	irq_unlock(key);

	if (tm->second != second_2 && tm->nanosecond < NSEC_PER_SEC / 2) {
		/* Second rollover has happened during first measurement: second register
		 * was read before second boundary and nanosecond register was read after.
		 * We will use second_2 as a new second value.
		 */
		tm->second = second_2;
	}

	return 0;
}

static int ptp_clock_stm32_adjust(const struct device *dev, int increment)
{
	DEVICE_DT_INST_ASSUME_ANY(dev);

	const struct ptp_clock_stm32_config *cfg = dev->config;
	const struct device *eth_dev = cfg->eth_dev;
	struct eth_stm32_hal_dev_data *eth_dev_data = eth_dev->data;
	ETH_HandleTypeDef *heth = &eth_dev_data->heth;
	int key, ret;

	if ((increment <= (int32_t)(-NSEC_PER_SEC)) ||
			(increment >= (int32_t)NSEC_PER_SEC)) {
		ret = -EINVAL;
	} else {
		key = irq_lock();

#if DT_HAS_COMPAT_STATUS_OKAY(st_stm32h7_ethernet)
		heth->Instance->MACSTSUR = 0;
		if (increment >= 0) {
			heth->Instance->MACSTNUR = increment;
		} else {
			heth->Instance->MACSTNUR = ETH_MACSTNUR_ADDSUB | (NSEC_PER_SEC + increment);
		}
		heth->Instance->MACTSCR |= ETH_MACTSCR_TSUPDT;
		while (heth->Instance->MACTSCR & ETH_MACTSCR_TSUPDT_Msk) {
			/* spin lock */
		}
#else
		heth->Instance->PTPTSHUR = 0;
		if (increment >= 0) {
			heth->Instance->PTPTSLUR = increment;
		} else {
			heth->Instance->PTPTSLUR = ETH_PTPTSLUR_TSUPNS | (-increment);
		}
		heth->Instance->PTPTSCR |= ETH_PTPTSCR_TSSTU;
		while (heth->Instance->PTPTSCR & ETH_PTPTSCR_TSSTU_Msk) {
			/* spin lock */
		}
#endif /* DT_HAS_COMPAT_STATUS_OKAY(st_stm32h7_ethernet) */

		ret = 0;
		irq_unlock(key);
	}

	return ret;
}

/* Limits of the rate offset in scaled ppm, 1 % is 10000 ppm */
#define ETH_STM32_PTP_SCALED_PPM_MIN                                                               \
	((CONFIG_ETH_STM32_HAL_PTP_CLOCK_ADJ_MIN_PCT - 100) * 10000 * PTP_CLOCK_SCALED_PPM_ONE)
#define ETH_STM32_PTP_SCALED_PPM_MAX                                                               \
	((CONFIG_ETH_STM32_HAL_PTP_CLOCK_ADJ_MAX_PCT - 100) * 10000 * PTP_CLOCK_SCALED_PPM_ONE)

static int ptp_clock_stm32_adjust_rate(const struct device *dev, int64_t scaled_ppm)
{
	DEVICE_DT_INST_ASSUME_ANY(dev);

	const struct ptp_clock_stm32_config *cfg = dev->config;
	const struct device *eth_dev = cfg->eth_dev;
	struct eth_stm32_hal_dev_data *eth_dev_data = eth_dev->data;
	ETH_HandleTypeDef *heth = &eth_dev_data->heth;
	int key, ret;
	uint32_t addend_val;

	key = irq_lock();

	/* Limit possible rate offset */
	if ((scaled_ppm < ETH_STM32_PTP_SCALED_PPM_MIN) ||
	    (scaled_ppm > ETH_STM32_PTP_SCALED_PPM_MAX)) {
		ret = -EINVAL;
		goto error;
	}

	/* Update addend register */
	ret = ptp_clock_adjust_by_scaled_ppm(eth_dev_data->ptp_nominal_addend, scaled_ppm,
					     &addend_val);
	if (ret != 0) {
		ret = -EINVAL;
		goto error;
	}

#if DT_HAS_COMPAT_STATUS_OKAY(st_stm32h7_ethernet)
	heth->Instance->MACTSAR = addend_val;
	heth->Instance->MACTSCR |= ETH_MACTSCR_TSADDREG;
	while (heth->Instance->MACTSCR & ETH_MACTSCR_TSADDREG_Msk) {
		/* spin lock */
	}
#else
	heth->Instance->PTPTSAR = addend_val;
	heth->Instance->PTPTSCR |= ETH_PTPTSCR_TSARU;
	while (heth->Instance->PTPTSCR & ETH_PTPTSCR_TSARU_Msk) {
		/* spin lock */
	}
#endif /* DT_HAS_COMPAT_STATUS_OKAY(st_stm32h7_ethernet) */

	ret = 0;

error:
	irq_unlock(key);

	return ret;
}

static void eth_stm32_ptp_enable_timestamping(ETH_HandleTypeDef *heth)
{
	/* Mask the Timestamp Trigger interrupt and enable timestamping */
#if DT_HAS_COMPAT_STATUS_OKAY(st_stm32h7_ethernet)
	heth->Instance->MACIER &= ~(ETH_MACIER_TSIE);
	heth->Instance->MACTSCR |= ETH_MACTSCR_TSENA;
#else
	heth->Instance->MACIMR &= ~(ETH_MACIMR_TSTIM);
	heth->Instance->PTPTSCR |= ETH_PTPTSCR_TSE;
#endif /* DT_HAS_COMPAT_STATUS_OKAY(st_stm32h7_ethernet) */
}

static void eth_stm32_ptp_set_addend(ETH_HandleTypeDef *heth, uint32_t addend_val)
{
#if DT_HAS_COMPAT_STATUS_OKAY(st_stm32h7_ethernet)
	heth->Instance->MACTSAR = addend_val;
	heth->Instance->MACTSCR |= ETH_MACTSCR_TSADDREG;
	while (heth->Instance->MACTSCR & ETH_MACTSCR_TSADDREG_Msk) {
		k_yield();
	}
#else
	heth->Instance->PTPTSAR = addend_val;
	heth->Instance->PTPTSCR |= ETH_PTPTSCR_TSARU;
	while (heth->Instance->PTPTSCR & ETH_PTPTSCR_TSARU_Msk) {
		k_yield();
	}
#endif /* DT_HAS_COMPAT_STATUS_OKAY(st_stm32h7_ethernet) */
}

static void eth_stm32_ptp_enable_fine_timestamp_update(ETH_HandleTypeDef *heth)
{
#if DT_HAS_COMPAT_STATUS_OKAY(st_stm32h7_ethernet)
	heth->Instance->MACTSCR |= ETH_MACTSCR_TSCFUPDT;
#else
	heth->Instance->PTPTSCR |= ETH_PTPTSCR_TSFCU;
#endif /* DT_HAS_COMPAT_STATUS_OKAY(st_stm32h7_ethernet) */
}

static void eth_stm32_ptp_enable_nsec_rollover(ETH_HandleTypeDef *heth)
{
#if DT_HAS_COMPAT_STATUS_OKAY(st_stm32h7_ethernet)
	heth->Instance->MACTSCR |= ETH_MACTSCR_TSCTRLSSR;
#else
	heth->Instance->PTPTSCR |= ETH_PTPTSCR_TSSSR;
#endif /* DT_HAS_COMPAT_STATUS_OKAY(st_stm32h7_ethernet) */
}

static void eth_stm32_ptp_init_timestamp(ETH_HandleTypeDef *heth)
{
#if DT_HAS_COMPAT_STATUS_OKAY(st_stm32h7_ethernet)
	heth->Instance->MACSTSUR = 0;
	heth->Instance->MACSTNUR = 0;
	heth->Instance->MACTSCR |= ETH_MACTSCR_TSINIT;
	while (heth->Instance->MACTSCR & ETH_MACTSCR_TSINIT_Msk) {
		k_yield();
	}
#else
	heth->Instance->PTPTSHUR = 0;
	heth->Instance->PTPTSLUR = 0;
	heth->Instance->PTPTSCR |= ETH_PTPTSCR_TSSTI;
	while (heth->Instance->PTPTSCR & ETH_PTPTSCR_TSSTI_Msk) {
		k_yield();
	}
#endif /* DT_HAS_COMPAT_STATUS_OKAY(st_stm32h7_ethernet) */
}

static DEVICE_API(ptp_clock, api) = {
	.set = ptp_clock_stm32_set,
	.get = ptp_clock_stm32_get,
	.adjust = ptp_clock_stm32_adjust,
	.adjust_rate = ptp_clock_stm32_adjust_rate,
#if ETH_STM32_HAS_FLEX_PPS
	.output = &dwmac_flexpps_provider,
#endif
};

BUILD_ASSERT(NSEC_PER_SEC % CONFIG_ETH_STM32_HAL_PTP_CLOCK_SRC_HZ == 0,
	     "PTP clock period must be an integer nanosecond value");

BUILD_ASSERT(NSEC_PER_SEC / CONFIG_ETH_STM32_HAL_PTP_CLOCK_SRC_HZ <= UINT8_MAX,
	     "PTP clock period is more than 255 nanoseconds");

#if ETH_STM32_HAS_FLEX_PPS && defined(CONFIG_PTP_CLOCK_STM32_HAL_OUTPUT_REARM)
BUILD_ASSERT(CONFIG_ETH_STM32_HAL_PTP_CLOCK_ADJ_MIN_PCT > 0 &&
		     CONFIG_ETH_STM32_HAL_PTP_CLOCK_ADJ_MIN_PCT <= 100,
	     "PTP clock minimum adjustment must include the nominal rate");
#endif

static int ptp_stm32_init(const struct device *dev)
{
	DEVICE_DT_INST_ASSUME_ANY(dev);

	const struct ptp_clock_stm32_config *cfg = dev->config;
	const struct device *const eth_dev = cfg->eth_dev;
	struct eth_stm32_hal_dev_data *eth_dev_data = eth_dev->data;
	const struct eth_stm32_hal_dev_cfg *eth_cfg = eth_dev->config;
	ETH_HandleTypeDef *heth = &eth_dev_data->heth;
	int ret;
	uint32_t ptp_clk_rate;
	uint32_t ss_incr_ns = NSEC_PER_SEC / CONFIG_ETH_STM32_HAL_PTP_CLOCK_SRC_HZ;

#if PTP_CLOCK_STM32_PINCTRL_ENABLED
	if (cfg->pincfg != NULL) {
		ret = pinctrl_apply_state(cfg->pincfg, PINCTRL_STATE_DEFAULT);
		if (ret < 0) {
			return ret;
		}
	}
#endif

	eth_dev_data->ptp_clock = dev;

	eth_stm32_ptp_enable_timestamping(heth);

	/* Query the MAC timestamp reference clock rate */
	clock_control_subsys_t rate_clk = (void *)&eth_cfg->pclken[eth_cfg->rate_pclken_idx];

	ret = clock_control_get_rate(DEVICE_DT_GET(STM32_CLOCK_CONTROL_NODE), rate_clk,
				     &ptp_clk_rate);
	if (ret) {
		LOG_ERR("Failed to query PTP reference clock");
		return -EIO;
	}

#if DT_HAS_COMPAT_STATUS_OKAY(st_stm32h7_ethernet)
	heth->Instance->MACSSIR = ss_incr_ns << ETH_MACMACSSIR_SSINC_Pos;
#else
	heth->Instance->PTPSSIR = ss_incr_ns;
#endif /* DT_HAS_COMPAT_STATUS_OKAY(st_stm32h7_ethernet) */

	/*
	 * Program timestamp addend register
	 *
	 * The nominal addend is the ratio between the desired PTP clock frequency and the
	 * MAC timestamp reference clock, scaled by the 2^32 range of the accumulator.
	 * Because that reference is derived from a physical oscillator, it might drift due
	 * to manufacturing tolerances and environmental effects (e.g. temperature). The
	 * addend gets adjusted by calling ptp_clock_stm32_adjust_rate().
	 */
	eth_dev_data->ptp_nominal_addend = (uint32_t)MIN(
		(BIT64(32) * CONFIG_ETH_STM32_HAL_PTP_CLOCK_SRC_HZ) / ptp_clk_rate, UINT32_MAX);

	eth_stm32_ptp_set_addend(heth, eth_dev_data->ptp_nominal_addend);

	eth_stm32_ptp_enable_fine_timestamp_update(heth);

	eth_stm32_ptp_enable_nsec_rollover(heth);

	eth_stm32_ptp_init_timestamp(heth);

#if ETH_STM32_HAS_FLEX_PPS
	const struct dwmac_flexpps_config output = {
		.base = (mm_reg_t)heth->Instance,
		.phc_lock = NULL,
		.feature2 = heth->Instance->MACHWF2R,
		.reference_hz = ptp_clk_rate,
		.resolution_ns = ss_incr_ns,
		.min_rate_pct = CONFIG_ETH_STM32_HAL_PTP_CLOCK_ADJ_MIN_PCT,
		.max_rate_pct = CONFIG_ETH_STM32_HAL_PTP_CLOCK_ADJ_MAX_PCT,
#ifdef ETH_MACPPSCR_MCGREN0_Pos
		.has_mcgren = true,
#endif
	};

	if (dwmac_flexpps_prepare(dev, &output)) {
		dwmac_flexpps_init(dev);
	}
#endif

	/* Set PTP Configuration done */
	heth->IsPtpConfigured = ETH_STM32_PTP_CONFIGURED;

	return 0;
}

#if ETH_STM32_HAS_FLEX_PPS
#define PTP_CLOCK_STM32_DATA_DEFINE(n) static struct dwmac_flexpps ptp_clock_stm32_data_##n;
#define PTP_CLOCK_STM32_DATA_GET(n)    &ptp_clock_stm32_data_##n
#else
#define PTP_CLOCK_STM32_DATA_DEFINE(n)
#define PTP_CLOCK_STM32_DATA_GET(n) NULL
#endif

#if PTP_CLOCK_STM32_PINCTRL_ENABLED
#define PTP_CLOCK_STM32_PINCTRL_DEFINE(n)                                                          \
	IF_ENABLED(DT_INST_PINCTRL_HAS_NAME(n, default), (PINCTRL_DT_INST_DEFINE(n);))
#define PTP_CLOCK_STM32_PINCTRL_CONFIG(n)                                                          \
	IF_ENABLED(DT_INST_PINCTRL_HAS_NAME(n, default),                                         \
		   (.pincfg = PINCTRL_DT_INST_DEV_CONFIG_GET(n),))
#else
#define PTP_CLOCK_STM32_PINCTRL_DEFINE(n)
#define PTP_CLOCK_STM32_PINCTRL_CONFIG(n)
#endif

#define PTP_CLOCK_STM32_INIT(n)                                                                    \
	PTP_CLOCK_STM32_PINCTRL_DEFINE(n)                                                          \
	static const struct ptp_clock_stm32_config ptp_clock_stm32_config_##n = {                  \
		.eth_dev = DEVICE_DT_GET(DT_INST_PARENT(n)), PTP_CLOCK_STM32_PINCTRL_CONFIG(n)};   \
	PTP_CLOCK_STM32_DATA_DEFINE(n)                                                             \
	DEVICE_DT_INST_DEFINE(n, ptp_stm32_init, NULL, PTP_CLOCK_STM32_DATA_GET(n),                \
			      &ptp_clock_stm32_config_##n, POST_KERNEL,                            \
			      CONFIG_PTP_CLOCK_INIT_PRIORITY, &api);

DT_INST_FOREACH_STATUS_OKAY(PTP_CLOCK_STM32_INIT)
