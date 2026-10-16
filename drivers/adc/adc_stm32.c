/*
 * Copyright (c) 2018 Kokoon Technology Limited
 * Copyright (c) 2019 Song Qiang <songqiang1304521@gmail.com>
 * Copyright (c) 2019 Endre Karlson
 * Copyright (c) 2020 Teslabs Engineering S.L.
 * Copyright (c) 2021 Marius Scholtz, RIC Electronics
 * Copyright (c) 2023 Hein Wessels, Nobleo Technology
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#define DT_DRV_COMPAT st_stm32_adc

#include <errno.h>

#include <zephyr/drivers/adc.h>
#include <zephyr/drivers/pinctrl.h>
#include <zephyr/dt-bindings/adc/stm32_adc.h>
#include <zephyr/device.h>
#include <zephyr/kernel.h>
#include <zephyr/init.h>
#include <zephyr/spinlock.h>
#include <zephyr/toolchain.h>
#include <zephyr/sys/byteorder.h>
#include <zephyr/sys/util.h>
#include <soc.h>
#include <stm32_bitops.h>
#include <stm32_cache.h>
#include <zephyr/pm/device.h>
#include <zephyr/pm/policy.h>
#include <stm32_ll_adc.h>
#include <stm32_ll_system.h>
#if defined(CONFIG_SOC_SERIES_STM32N6X) || \
	defined(CONFIG_SOC_SERIES_STM32U3X) || \
	defined(CONFIG_SOC_SERIES_STM32U5X)
#include <stm32_ll_pwr.h>
#endif /* CONFIG_SOC_SERIES_STM32U5X */

#ifdef CONFIG_ADC_STM32_DMA
#include <zephyr/drivers/dma/dma_stm32.h>
#include <zephyr/drivers/dma.h>
#include <stm32_ll_dma.h>
#endif

#define ADC_CONTEXT_USES_KERNEL_TIMER
#define ADC_CONTEXT_ENABLE_ON_COMPLETE
#include "adc_context.h"

#define LOG_LEVEL CONFIG_ADC_LOG_LEVEL
#include <zephyr/logging/log.h>
LOG_MODULE_REGISTER(adc_stm32);

#include <zephyr/drivers/clock_control/stm32_clock_control.h>
#include <zephyr/irq.h>
#include <zephyr/mem_mgmt/mem_attr.h>

#if defined(CONFIG_SOC_SERIES_STM32H7X) || defined(CONFIG_SOC_SERIES_STM32H7RSX)
#include <zephyr/dt-bindings/memory-attr/memory-attr-arm.h>
#endif

#include <zephyr/linker/linker-defs.h>

#if defined(CONFIG_STM32_HAL2)
#define STM32_ADC_DECIMAL_NB_TO_CHANNEL	LL_ADC_DECIMAL_NB_TO_CHANNEL
#define STM32_ADC_COMMON_INSTANCE	ADC_COMMON_INSTANCE
#define STM32_IN_ADC_SINGLE_ENDED	LL_ADC_IN_SINGLE_ENDED
#if defined(LL_ADC_IN_DIFFERENTIAL)
#define STM32_IN_ADC_DIFFERENTIAL_ENDED	LL_ADC_IN_DIFFERENTIAL
#endif /* LL_ADC_IN_DIFFERENTIAL */
#define STM32_ADC_OVS_REG_CONTINUED	LL_ADC_OVS_REG_CONTINUED
#else /* CONFIG_STM32_HAL2 */
#define STM32_ADC_DECIMAL_NB_TO_CHANNEL	__LL_ADC_DECIMAL_NB_TO_CHANNEL
#define STM32_ADC_COMMON_INSTANCE	__LL_ADC_COMMON_INSTANCE
#if defined(LL_ADC_SINGLE_ENDED)
#define STM32_IN_ADC_SINGLE_ENDED	LL_ADC_SINGLE_ENDED
#endif /* LL_ADC_SINGLE_ENDED */
#if defined(LL_ADC_DIFFERENTIAL_ENDED)
#define STM32_IN_ADC_DIFFERENTIAL_ENDED	LL_ADC_DIFFERENTIAL_ENDED
#endif /* LL_ADC_DIFFERENTIAL_ENDED */
#if defined(LL_ADC_OVS_GRP_REGULAR_CONTINUED)
#define STM32_ADC_OVS_REG_CONTINUED	LL_ADC_OVS_GRP_REGULAR_CONTINUED
#endif /* LL_ADC_OVS_GRP_REGULAR_CONTINUED */
#endif /* CONFIG_STM32_HAL2 */

/* Here are some redefinitions of ADC versions for better readability */
#if defined(CONFIG_SOC_SERIES_STM32F3X)
#if defined(ADC1_V2_5)
#define STM32F37X_ADC /* F37x */
#elif defined(ADC5_V1_1)
#define STM32F3XX_ADC /* Other F3xx */
#endif /* ADC5_V1_1 */
#elif defined(CONFIG_SOC_SERIES_STM32H7X)
#if defined(ADC_VER_V5_V90)
#define STM32H72X_ADC /* H72x and H73x */
#elif defined(ADC_VER_V5_X)
#define STM32H74X_ADC /* H74x and H75x */
#elif defined(ADC_VER_V5_3)
#define STM32H7AX_ADC /* H7Ax and H7Bx */
#endif /* ADC_VER_V5_3 */
#endif /* CONFIG_SOC_SERIES_STM32H7X */

/*
 * Other ADC versions:
 * compat st_stm32f1_adc -> STM32F1, F37x (ADC1_V2_5)
 * compat st_stm32f4_adc -> STM32F2, F4, F7, L1
 */

/* Clock source values */
#define SYNC			1
#define ASYNC			2

/* Sequencer type */
#define SEQUENCER_FIXED		0
#define SEQUENCER_PROGRAMMABLE	1

/* Oversampler type */
#define OVERSAMPLER_NONE	0
#define OVERSAMPLER_MINIMAL	1
#define OVERSAMPLER_EXTENDED	2

/* Internal regulator type */
#define INTERNAL_REGULATOR_NONE			0
#define INTERNAL_REGULATOR_STARTUP_SW_DELAY	1
#define INTERNAL_REGULATOR_STARTUP_HW_STATUS	2

/* WAIT_FOR() timeouts. Match the previous busy-wait budgets (ADRDY: 1 ms,
 * EOC: 10 ms) without leaving raw literals at the call sites.
 */
#define ADC_STM32_ADRDY_TIMEOUT_US (1U * USEC_PER_MSEC)
#define ADC_STM32_EOC_TIMEOUT_US   (10U * USEC_PER_MSEC)
#define ADC_STM32_POLL_INTERVAL_US 1U

#define ADC_STM32_DT_INST_PROP_OR_IS_EQ(inst, prop, default_value, compare_value)		\
	IS_EQ(DT_INST_PROP_OR(inst, prop, default_value), compare_value) ||

#define ADC_STM32_DT_INST_STRING_IS_EQ(inst, prop, compare_value, prefix)			\
	IS_EQ(CONCAT(prefix, DT_INST_STRING_UPPER_TOKEN(inst, prop)), compare_value) ||

#define ADC_STM32_DT_PROP_OR_IS_EQ(node_id, prop, default_value, compare_value)			\
	IS_EQ(DT_PROP_OR(node_id, prop, default_value), compare_value) ||

#define ADC_STM32_DT_ANY_INT_PROP_IS_EQ(prop, value)						\
	(DT_INST_FOREACH_STATUS_OKAY_VARGS(ADC_STM32_DT_INST_PROP_OR_IS_EQ, prop, 0, value) 0)

#define ADC_STM32_DT_ANY_STRING_PROP_IS_EQ(prop, value, prefix)					\
	(DT_INST_FOREACH_STATUS_OKAY_VARGS(ADC_STM32_DT_INST_STRING_IS_EQ, prop, value, prefix) 0)

#define ADC_STM32_DT_ANY_INST_HAS_NUM_COMMON_SAMPLING_TIME_CHANNELS(value)			\
	ADC_STM32_DT_ANY_INT_PROP_IS_EQ(num_sampling_time_common_channels, value)

#define ADC_STM32_DT_ANY_INST_HAS_SEQUENCER_TYPE(value)						\
	ADC_STM32_DT_ANY_STRING_PROP_IS_EQ(st_adc_sequencer, value, SEQUENCER_)

#define ADC_STM32_DT_ANY_INST_HAS_OVERSAMPLER_TYPE(value)					\
	ADC_STM32_DT_ANY_STRING_PROP_IS_EQ(st_adc_oversampler, value, OVERSAMPLER_)

#define ADC_STM32_DT_ANY_INST_HAS_INTERNAL_REGULATOR_TYPE(value)				\
	ADC_STM32_DT_ANY_STRING_PROP_IS_EQ(st_adc_internal_regulator, value, INTERNAL_REGULATOR_)

#define ADC_STM32_DT_ANY_INST_HAS_DEEP_POWERDOWN						\
	ADC_STM32_DT_ANY_INT_PROP_IS_EQ(st_adc_has_deep_powerdown, 1)

#define ADC_STM32_DT_ANY_INST_HAS_CHANNEL_PRESELECTION						\
	ADC_STM32_DT_ANY_INT_PROP_IS_EQ(st_adc_has_channel_preselection, 1)

#define ADC_STM32_DT_ANY_INST_HAS_DIFFERENTIAL_SUPPORT						\
	ADC_STM32_DT_ANY_INT_PROP_IS_EQ(st_adc_has_differential_support, 1)

#define ADC_STM32_DT_ANY_NODE_HAS_DIFFERENTIAL(node_id)						\
	(DT_FOREACH_CHILD_VARGS(node_id, ADC_STM32_DT_PROP_OR_IS_EQ, zephyr_differential, 0, 1) 0)

#ifdef CONFIG_ADC_STM32_VREFINT_CALIBRATE

#include <zephyr/cache.h>
#include <zephyr/nvmem.h>

#define STM32_VREFINT_MEAS_RES 12U

/*
 * Match st,stm32-vref nodes (including disabled) whose io-channels controller
 * is this ADC child node. Disabled nodes still describe the silicon mux. Nested
 * IF_ENABLED avoids expanding DT_IO_CHANNELS_CTLR on nodes without io-channels.
 */
#define STM32_VREF_NODE_IF_CTLR(child, adc_node)                                                   \
	IF_ENABLED(DT_SAME_NODE(DT_IO_CHANNELS_CTLR(child), adc_node), (child,))

#define STM32_VREF_NODE_IF_HAS_IO(child, adc_node)                                                 \
	IF_ENABLED(DT_NODE_HAS_PROP(child, io_channels), (STM32_VREF_NODE_IF_CTLR(child, adc_node)))

#define STM32_VREF_NODE_IF_FOR_ADC(child, adc_node)                                                \
	IF_ENABLED(DT_NODE_HAS_COMPAT(child, st_stm32_vref),                                       \
		   (STM32_VREF_NODE_IF_HAS_IO(child, adc_node)))

#define STM32_ADC_VREF_MATCH_LIST(node_id)                                                         \
	DT_FOREACH_CHILD_VARGS(DT_ROOT, STM32_VREF_NODE_IF_FOR_ADC, node_id)

#define STM32_ADC_HAS_VREFINT(node_id)                                                             \
	COND_CODE_1(IS_EMPTY(STM32_ADC_VREF_MATCH_LIST(node_id)), (0), (1))

#define STM32_ADC_VREF_NODE(node_id) GET_ARG_N(1, STM32_ADC_VREF_MATCH_LIST(node_id))

#define STM32_ADC_VREFINT_CHANNEL(node_id)                                                         \
	COND_CODE_1(STM32_ADC_HAS_VREFINT(node_id),                                                \
		    (DT_IO_CHANNELS_INPUT(STM32_ADC_VREF_NODE(node_id))), (0))

#define STM32_ADC_VREFINT_CAL_MV(node_id)                                                          \
	COND_CODE_1(STM32_ADC_HAS_VREFINT(node_id),                                                \
		    (DT_PROP(STM32_ADC_VREF_NODE(node_id), vrefint_cal_mv)), (0))

#define STM32_ADC_VREFINT_CAL_SHIFT(node_id)                                                       \
	COND_CODE_1(STM32_ADC_HAS_VREFINT(node_id), \
		    (DT_PROP(STM32_ADC_VREF_NODE(node_id), vrefint_cal_resolution) - \
		     STM32_VREFINT_MEAS_RES), \
		    (0))

#ifdef CONFIG_ADC_STM32_VREFINT_CALIB_VIA_NVMEM
#define STM32_ADC_VREFINT_CAL_SRC(node_id)                                                         \
	.vrefint_cal_cell = COND_CODE_1( \
		STM32_ADC_HAS_VREFINT(node_id), \
		(NVMEM_CELL_GET_BY_IDX(STM32_ADC_VREF_NODE(node_id), 0)), \
		({0})),
#else
#define VREFINT_CAL_PTR_INIT(nvmc)                                                                 \
	((const uint16_t *)(DT_REG_ADDR(DT_MTD_FROM_NVMEM_CELL(nvmc)) + DT_REG_ADDR(nvmc)))
#define STM32_ADC_VREFINT_CAL_SRC(node_id)                                                         \
	.vrefint_cal_ptr = COND_CODE_1( \
		STM32_ADC_HAS_VREFINT(node_id), \
		(VREFINT_CAL_PTR_INIT(DT_NVMEM_CELL(STM32_ADC_VREF_NODE(node_id)))), \
		(NULL)),
#endif

K_MUTEX_DEFINE(stm32_adc_vref_lock);

static struct {
	uint16_t mv;
	bool valid;
} stm32_adc_vref;

#endif /* CONFIG_ADC_STM32_VREFINT_CALIBRATE */

#if ADC_STM32_DT_ANY_INST_HAS_SEQUENCER_TYPE(SEQUENCER_PROGRAMMABLE)

#if defined(LL_ADC_REG_RANK_28)
#define MAX_RANK	28
#elif defined(LL_ADC_REG_RANK_27)
#define MAX_RANK	27
#else
#define MAX_RANK	16
#endif

#define RANK(i, _)	CONCAT(LL_ADC_REG_RANK_, UTIL_INC(i))
static const uint32_t table_rank[] = {
	LISTIFY(MAX_RANK, RANK, (,))};

#define SEQ_LEN(i, _)	CONCAT(LL_ADC_REG_SEQ_SCAN_ENABLE_, UTIL_INC(UTIL_INC(i)), RANKS)
/* Length of this array signifies the maximum sequence length */
static const uint32_t table_seq_len[] = {
	LL_ADC_REG_SEQ_SCAN_DISABLE,
	LISTIFY(UTIL_DEC(MAX_RANK), SEQ_LEN, (,))
};

#endif /* ADC_STM32_DT_ANY_INST_HAS_SEQUENCER_TYPE(SEQUENCER_PROGRAMMABLE) */

#ifdef CONFIG_ADC_STM32_INJECTED_CHANNELS

#define STM32_REG_SEQ_PRIORITY	0U
#define STM32_INJ_SEQ_PRIORITY	1U

/* Max number of injected channels  */
#define STM32_NB_INJECTED_CHANNELS	4

/* This macro, coupled with listify, creates an array containing values LL_ADC_INJ_RANK_x,
 * where x ranges from 1 to STM32_NB_INJECTED_CHANNELS
 */
#define INJ_RANK(i, _)	CONCAT(LL_ADC_INJ_RANK_, UTIL_INC(i))
static const uint32_t table_inj_rank[] = {
	LISTIFY(STM32_NB_INJECTED_CHANNELS, INJ_RANK, (,))
};

/* This macro, coupled with listify, creates an array containing values
 * LL_ADC_INJ_SEQ_SCAN_ENABLE_x_RANKS, where x ranges from 2 to STM32_NB_INJECTED_CHANNELS
 */
#define INJ_SEQ_LEN(i, _)	CONCAT(LL_ADC_INJ_SEQ_SCAN_ENABLE_, UTIL_INC(UTIL_INC(i)), RANKS)
/* Length of this array signifies the maximum sequence length */
static const uint32_t table_inj_seq_len[] = {
	LL_ADC_INJ_SEQ_SCAN_DISABLE,
	LISTIFY(UTIL_DEC(STM32_NB_INJECTED_CHANNELS), INJ_SEQ_LEN, (,))
};

#endif /* CONFIG_ADC_STM32_INJECTED_CHANNELS */

/* Number of different sampling time values */
#define STM32_NB_SAMPLING_TIME	8

/* Tables indexed by internal input have no slot for STM32_ADC_INPUT_NONE */
#define STM32_INTERNAL_INPUT_IDX(input)	((input) - STM32_ADC_INPUT_VREFINT)

/* Marks an internal input not wired to any channel */
#define STM32_NO_INTERNAL_CHANNEL	UINT8_MAX

#ifdef CONFIG_ADC_STM32_DMA
struct stream {
	const struct device *dma_dev;
	uint32_t channel;
	struct dma_config dma_cfg;
	struct dma_block_config dma_blk_cfg;
	uint8_t priority;
};
#endif /* CONFIG_ADC_STM32_DMA */

typedef uint16_t adc_data_size_t;

struct adc_stm32_data {
	struct k_spinlock lock;
	uint8_t vref_refcounter;
	uint8_t tempsensor_refcounter;
	uint8_t vbat_refcounter;
};

struct adc_sub_stm32_data {
	struct adc_context ctx;
	const struct device *dev;
	adc_data_size_t *buffer;
	adc_data_size_t *repeat_buffer;

	uint8_t resolution;
	uint32_t channels;
	/* Channel id wired to each input (STM32_NO_INTERNAL_CHANNEL if none) */
	uint8_t internal_channel_id[STM32_NB_INTERNAL_INPUTS];
	/* Bitmask of STM32_ADC_INPUT_* currently enabled by this ADC */
	uint32_t internal_channel_mask;
	uint8_t channel_count;
	uint8_t samples_count;
	int8_t acq_time_index[2];

#ifdef CONFIG_ADC_STM32_INJECTED_CHANNELS
	struct adc_context inj_ctx;
	adc_data_size_t *inj_buffer;
	uint32_t inj_channels;
	uint8_t inj_channel_count;
#endif /* CONFIG_ADC_STM32_INJECTED_CHANNELS */

#ifdef CONFIG_ADC_STM32_DMA
	volatile int dma_error;
	struct stream dma;
#endif
#ifdef CONFIG_ADC_STREAM
	struct rtio_iodev_sqe *sqe;
#endif /* CONFIG_ADC_STREAM */
};

#ifdef CONFIG_ADC_STREAM
struct adc_stm32_rtio_data {
	uint64_t timestamp;
	uint16_t vref_mv;
	uint16_t res: 5;
	uint16_t channel_count: 6;
} __packed;
#endif /* CONFIG_ADC_STREAM */

struct adc_stm32_clk_cfg {
	const struct stm32_pclken pclken;
	const struct stm32_pclken pclken_ker;
	const struct stm32_pclken pclken_pre;
	bool has_pclken_ker		:1;
	bool has_pclken_pre		:1;
};

struct adc_stm32_cfg {
	ADC_Common_TypeDef *base;
	const struct adc_stm32_clk_cfg *clk_cfg;
	uint32_t clk_prescaler;
	const uint8_t *table_raw_resolution;
	const uint32_t *table_ll_resolution;
	const uint16_t sampling_time_table[STM32_NB_SAMPLING_TIME];
	int8_t table_resolution_size;
	int8_t num_sampling_time_common_channels;
	int8_t sequencer_type;
	int8_t oversampler_type;
	int8_t internal_regulator;
	bool has_deep_powerdown		:1;
	bool has_channel_preselection	:1;
	bool has_differential_support	:1;
	bool has_injected_support	:1;
};

struct adc_sub_stm32_cfg {
	ADC_TypeDef *base;
	const struct device *parent;
	void (*irq_cfg_func)(void);
	const struct adc_stm32_clk_cfg *clk_cfg;
	const struct pinctrl_dev_config *pcfg;
	bool differential_channels_used	:1;
#ifdef CONFIG_ADC_STM32_VREFINT_CALIBRATE
	bool has_vrefint: 1;
	uint8_t vrefint_channel;
	uint8_t vrefint_cal_shift;
	uint16_t vrefint_cal_mv;
#ifdef CONFIG_ADC_STM32_VREFINT_CALIB_VIA_NVMEM
	struct nvmem_cell vrefint_cal_cell;
#else
	const uint16_t *vrefint_cal_ptr;
#endif
#endif
};

static const struct adc_stm32_cfg *adc_stm32_get_parent_cfg(const struct adc_sub_stm32_cfg *config)
{
	return config->parent->config;
}

__maybe_unused
static const struct adc_stm32_clk_cfg *adc_stm32_get_clk_cfg(const struct adc_sub_stm32_cfg *config)
{
	if (DT_HAS_COMPAT_STATUS_OKAY(st_stm32f1_adc) ||
	    DT_HAS_COMPAT_STATUS_OKAY(st_stm32f4_adc)) {
		return config->clk_cfg;
	} else {
		return adc_stm32_get_parent_cfg(config)->clk_cfg;
	}
}

static void adc_stm32_pm_policy_state_lock_get(void)
{
	pm_policy_state_lock_get(PM_STATE_SUSPEND_TO_IDLE, PM_ALL_SUBSTATES);
	if (IS_ENABLED(CONFIG_PM_S2RAM)) {
		pm_policy_state_lock_get(PM_STATE_SUSPEND_TO_RAM, PM_ALL_SUBSTATES);
	}
}

static void adc_stm32_pm_policy_state_lock_put(void)
{
	pm_policy_state_lock_put(PM_STATE_SUSPEND_TO_IDLE, PM_ALL_SUBSTATES);
	if (IS_ENABLED(CONFIG_PM_S2RAM)) {
		pm_policy_state_lock_put(PM_STATE_SUSPEND_TO_RAM, PM_ALL_SUBSTATES);
	}
}

static void adc_stm32_set_common_internal_channel(const struct device *dev,
						  uint32_t ll_path_internal, uint8_t *refcounter)
{
	const struct adc_sub_stm32_cfg *config = dev->config;
	__maybe_unused ADC_TypeDef *adc = config->base;
	struct adc_stm32_data *parent_data = config->parent->data;
	k_spinlock_key_t key;

	key = k_spin_lock(&parent_data->lock);
	(*refcounter)++;
	if (*refcounter == 1U) {
		/* Enable the internal channel if this is the first reference, no need otherwise */
		uint32_t path = LL_ADC_GetCommonPathInternalCh(STM32_ADC_COMMON_INSTANCE(adc));

		LL_ADC_SetCommonPathInternalCh(STM32_ADC_COMMON_INSTANCE(adc),
					       path | ll_path_internal);
	}
	k_spin_unlock(&parent_data->lock, key);
}

static bool adc_stm32_internal_channel_supported(const struct device *dev, uint8_t internal_channel)
{
	__maybe_unused const struct adc_sub_stm32_cfg *config = dev->config;

	switch (internal_channel) {
	case STM32_ADC_INPUT_VREFINT:
		return true;
#ifdef LL_ADC_PATH_INTERNAL_TEMPSENSOR
	case STM32_ADC_INPUT_TEMPSENSOR:
		return true;
#endif
#ifdef LL_ADC_PATH_INTERNAL_VBAT
	case STM32_ADC_INPUT_VBAT:
		return true;
#endif
#if defined(LL_ADC_PATH_INTERNAL_VDDCORE) || defined(CONFIG_SOC_SERIES_STM32H5X)
	case STM32_ADC_INPUT_VDDCORE:
		return true;
#endif
#ifdef CONFIG_SOC_SERIES_STM32U5X
	case STM32_ADC_INPUT_DAC1_OUT1:
	case STM32_ADC_INPUT_DAC1_OUT2:
		return config->base == ADC4;
#endif
	default:
		return false;
	}
}

/* Record which internal input a channel is wired to.
 * An input is wired to one channel and a channel carries one input: last setup wins.
 */
static int adc_stm32_assign_internal_channel(const struct device *dev, uint8_t channel_id,
					     uint8_t internal_channel)
{
	struct adc_sub_stm32_data *data = dev->data;

	if (internal_channel > STM32_NB_INTERNAL_INPUTS) {
		return -EINVAL;
	}

	if ((internal_channel != STM32_ADC_INPUT_NONE) &&
	    !adc_stm32_internal_channel_supported(dev, internal_channel)) {
		LOG_ERR("Internal input %u not supported on this ADC", internal_channel);
		return -ENOTSUP;
	}

	for (uint8_t i = 0; i < STM32_NB_INTERNAL_INPUTS; i++) {
		if (data->internal_channel_id[i] == channel_id) {
			data->internal_channel_id[i] = STM32_NO_INTERNAL_CHANNEL;
		}
	}

	if (internal_channel != STM32_ADC_INPUT_NONE) {
		data->internal_channel_id[STM32_INTERNAL_INPUT_IDX(internal_channel)] = channel_id;
	}

	return 0;
}

/* The input must have been checked with adc_stm32_internal_channel_supported() */
static void adc_stm32_set_internal_channel(const struct device *dev, uint8_t internal_channel)
{
	const struct adc_sub_stm32_cfg *config = dev->config;
	struct adc_sub_stm32_data *data = dev->data;
	__maybe_unused ADC_TypeDef *adc = config->base;
	struct adc_stm32_data *parent_data = config->parent->data;

	if ((data->internal_channel_mask & BIT(internal_channel)) != 0U) {
		return;
	}
	data->internal_channel_mask |= BIT(internal_channel);

	switch (internal_channel) {
	case STM32_ADC_INPUT_VREFINT:
		adc_stm32_set_common_internal_channel(dev, LL_ADC_PATH_INTERNAL_VREFINT,
						      &parent_data->vref_refcounter);
#ifdef LL_ADC_DELAY_VREFINT_STAB_US
		k_usleep(LL_ADC_DELAY_VREFINT_STAB_US);
#endif
		break;
#ifdef LL_ADC_PATH_INTERNAL_TEMPSENSOR
	case STM32_ADC_INPUT_TEMPSENSOR:
		adc_stm32_set_common_internal_channel(dev, LL_ADC_PATH_INTERNAL_TEMPSENSOR,
						      &parent_data->tempsensor_refcounter);
		k_usleep(LL_ADC_DELAY_TEMPSENSOR_STAB_US);
		break;
#endif
#ifdef LL_ADC_PATH_INTERNAL_VBAT
	case STM32_ADC_INPUT_VBAT:
		adc_stm32_set_common_internal_channel(dev, LL_ADC_PATH_INTERNAL_VBAT,
						      &parent_data->vbat_refcounter);
		break;
#endif
#if defined(LL_ADC_PATH_INTERNAL_VDDCORE) || defined(CONFIG_SOC_SERIES_STM32H5X)
	case STM32_ADC_INPUT_VDDCORE:
#if defined(CONFIG_SOC_SERIES_STM32MP13X)
		/* Acts on ADC2->OR, whatever the instance */
		LL_ADC_SetCommonPathInternalChAdd(STM32_ADC_COMMON_INSTANCE(adc),
						  LL_ADC_PATH_INTERNAL_VDDCORE);
#elif defined(LL_ADC_PATH_INTERNAL_VDDCORE)
		LL_ADC_SetPathInternalChAdd(adc, LL_ADC_PATH_INTERNAL_VDDCORE);
#else
		LL_ADC_EnableChannelVDDcore(adc);
#endif
		break;
#endif
#ifdef CONFIG_SOC_SERIES_STM32U5X
	case STM32_ADC_INPUT_DAC1_OUT1:
		stm32_reg_clear_bits(&adc->OR, ADC_OR_CHN0SEL);
		break;
	case STM32_ADC_INPUT_DAC1_OUT2:
		stm32_reg_set_bits(&adc->OR, ADC_OR_CHN0SEL);
		break;
#endif
	default:
		break;
	}
}

/* Enable the internal inputs wired to the channels of the sequence */
static void adc_stm32_enable_internal_channels(const struct device *dev, uint32_t channels)
{
	struct adc_sub_stm32_data *data = dev->data;

	for (uint8_t i = 0; i < STM32_NB_INTERNAL_INPUTS; i++) {
		uint8_t id = data->internal_channel_id[i];

		if ((id != STM32_NO_INTERNAL_CHANNEL) && ((channels & BIT(id)) != 0U)) {
			adc_stm32_set_internal_channel(dev, i + STM32_ADC_INPUT_VREFINT);
		}
	}
}

static __maybe_unused void adc_stm32_clear_common_internal_channel(const struct device *dev,
								   uint32_t ll_path_internal,
								   uint8_t *refcounter)
{
	const struct adc_sub_stm32_cfg *config = dev->config;
	__maybe_unused ADC_TypeDef *adc = config->base;
	struct adc_stm32_data *parent_data = config->parent->data;
	k_spinlock_key_t key;

	key = k_spin_lock(&parent_data->lock);
	(*refcounter)--;
	if (*refcounter == 0U) {
		uint32_t path = LL_ADC_GetCommonPathInternalCh(STM32_ADC_COMMON_INSTANCE(adc));

		LL_ADC_SetCommonPathInternalCh(STM32_ADC_COMMON_INSTANCE(adc),
					       path & ~ll_path_internal);
	}
	k_spin_unlock(&parent_data->lock, key);
}

#ifndef CONFIG_ADC_STM32_INJECTED_CHANNELS
static void adc_stm32_clear_internal_channels(const struct device *dev)
{
	struct adc_sub_stm32_data *data = dev->data;
	const struct adc_sub_stm32_cfg *config = dev->config;
	struct adc_stm32_data *parent_data = config->parent->data;
	__maybe_unused ADC_TypeDef *adc = config->base;

	if ((data->internal_channel_mask & BIT(STM32_ADC_INPUT_VREFINT)) != 0U) {
		adc_stm32_clear_common_internal_channel(dev, LL_ADC_PATH_INTERNAL_VREFINT,
							&parent_data->vref_refcounter);
	}

#ifdef LL_ADC_PATH_INTERNAL_TEMPSENSOR
	if ((data->internal_channel_mask & BIT(STM32_ADC_INPUT_TEMPSENSOR)) != 0U) {
		adc_stm32_clear_common_internal_channel(dev, LL_ADC_PATH_INTERNAL_TEMPSENSOR,
							&parent_data->tempsensor_refcounter);
	}
#endif /* LL_ADC_PATH_INTERNAL_TEMPSENSOR */

#ifdef LL_ADC_PATH_INTERNAL_VBAT
	if ((data->internal_channel_mask & BIT(STM32_ADC_INPUT_VBAT)) != 0U) {
		adc_stm32_clear_common_internal_channel(dev, LL_ADC_PATH_INTERNAL_VBAT,
							&parent_data->vbat_refcounter);
	}
#endif /* LL_ADC_PATH_INTERNAL_VBAT */

	if ((data->internal_channel_mask & BIT(STM32_ADC_INPUT_VDDCORE)) != 0U) {
#if defined(CONFIG_SOC_SERIES_STM32MP13X)
		LL_ADC_SetCommonPathInternalChRem(STM32_ADC_COMMON_INSTANCE(adc),
						  LL_ADC_PATH_INTERNAL_VDDCORE);
#elif defined(LL_ADC_PATH_INTERNAL_VDDCORE)
		LL_ADC_SetPathInternalChRem(adc, LL_ADC_PATH_INTERNAL_VDDCORE);
#elif defined(CONFIG_SOC_SERIES_STM32H5X)
		LL_ADC_DisableChannelVDDcore(adc);
#endif
	}

#ifdef CONFIG_SOC_SERIES_STM32U5X
	/* DACx_OUTx is a select, not a path: restore the reset value of the selector */
	if ((data->internal_channel_mask & BIT(STM32_ADC_INPUT_DAC1_OUT2)) != 0U) {
		stm32_reg_clear_bits(&adc->OR, ADC_OR_CHN0SEL);
	}
#endif

	/* Reset the internal channel mask before next acquisition */
	data->internal_channel_mask = 0U;
}
#endif /* CONFIG_ADC_STM32_INJECTED_CHANNELS */

#ifdef CONFIG_ADC_STM32_VREFINT_CALIBRATE

static int adc_stm32_ref_get(const struct device *dev, enum adc_reference ref, uint16_t *vref_mv)
{
	const struct adc_driver_api *api = DEVICE_API_GET(adc, dev);

	if (vref_mv == NULL) {
		return -EINVAL;
	}
	if (ref != ADC_REF_INTERNAL) {
		return -ENOTSUP;
	}

	k_mutex_lock(&stm32_adc_vref_lock, K_FOREVER);
	*vref_mv = stm32_adc_vref.valid ? stm32_adc_vref.mv : api->ref_internal;
	k_mutex_unlock(&stm32_adc_vref_lock);

	return (*vref_mv == 0U) ? -ENODATA : 0;
}

static bool adc_stm32_is_vrefint_owner(const struct device *dev)
{
	const struct adc_sub_stm32_cfg *cfg = dev->config;

	return cfg->has_vrefint;
}

#endif /* CONFIG_ADC_STM32_VREFINT_CALIBRATE */

#ifdef CONFIG_ADC_STM32_DMA
static void adc_stm32_enable_dma_transfer(ADC_TypeDef *adc)
{
	/* Allow ADC to create DMA request and set to one-shot mode as implemented in HAL drivers */
#if DT_HAS_COMPAT_STATUS_OKAY(st_stm32f1_adc)
	/* Only modify CR2 register if DMA bit is not already set, otherwise
	 * when ADON=1 a conversion is triggered
	 */
	if (LL_ADC_REG_GetDMATransfer(adc) != LL_ADC_REG_DMA_TRANSFER_UNLIMITED) {
		LL_ADC_REG_SetDMATransfer(adc, LL_ADC_REG_DMA_TRANSFER_UNLIMITED);
	}
#elif defined(LL_ADC_REG_DR_TRANSFER)
	/* H72x ADC3 and U5 ADC4 are different from the rest, but this call works also for them,
	 * so no need to call their specific function
	 */
	LL_ADC_REG_SetDataTransferMode(adc, LL_ADC_REG_DMA_TRANSFER_LIMITED);
#else
	/* Default mechanism for other MCUs */
	LL_ADC_REG_SetDMATransfer(adc, LL_ADC_REG_DMA_TRANSFER_LIMITED);
#endif
}

__maybe_unused static void adc_stm32_disable_dma_transfer(ADC_TypeDef *adc)
{
#if DT_HAS_COMPAT_STATUS_OKAY(st_stm32f1_adc)
	if (LL_ADC_REG_GetDMATransfer(adc) != LL_ADC_REG_DMA_TRANSFER_NONE) {
		/* Only modify CR2 register if DMA bit is already set,
		 * otherwise when ADON=1 a conversion is triggered.
		 */
		LL_ADC_REG_SetDMATransfer(adc, LL_ADC_REG_DMA_TRANSFER_NONE);
	}
#elif defined(LL_ADC_REG_DR_TRANSFER)
	LL_ADC_REG_SetDataTransferMode(adc, LL_ADC_REG_DR_TRANSFER);
#else
	LL_ADC_REG_SetDMATransfer(adc, LL_ADC_REG_DMA_TRANSFER_NONE);
#endif
}

static int adc_stm32_dma_start(const struct device *dev,
			       void *buffer, size_t channel_count)
{
	const struct adc_sub_stm32_cfg *config = dev->config;
	ADC_TypeDef *adc = config->base;
	struct adc_sub_stm32_data *data = dev->data;
	struct dma_block_config *blk_cfg;
	int ret;

	struct stream *dma = &data->dma;

	blk_cfg = &dma->dma_blk_cfg;

	/* Prepare the block_size */
	blk_cfg->block_size = channel_count * dma->dma_cfg.source_data_size;

	/* Source and destination */
	blk_cfg->source_address = (uint32_t)LL_ADC_DMA_GetRegAddr(adc, LL_ADC_DMA_REG_REGULAR_DATA);
	blk_cfg->source_addr_adj = DMA_ADDR_ADJ_NO_CHANGE;
	blk_cfg->source_reload_en = 0;

	blk_cfg->dest_address = (uint32_t)buffer;
	blk_cfg->dest_addr_adj = DMA_ADDR_ADJ_INCREMENT;
	blk_cfg->dest_reload_en = 0;

	/* Manually set the FIFO threshold to 1/4 because the
	 * dmamux DTS entry does not contain fifo threshold
	 */
	blk_cfg->fifo_mode_control = 0;

	/* direction is given by the DT */
	dma->dma_cfg.head_block = blk_cfg;
	dma->dma_cfg.user_data = data;

	ret = dma_config(data->dma.dma_dev, data->dma.channel,
			 &dma->dma_cfg);
	if (ret != 0) {
		LOG_ERR("Problem setting up DMA: %d", ret);
		return ret;
	}

	adc_stm32_enable_dma_transfer(adc);

	data->dma_error = 0;
	ret = dma_start(data->dma.dma_dev, data->dma.channel);
	if (ret != 0) {
		LOG_ERR("Problem starting DMA: %d", ret);
		return ret;
	}

	LOG_DBG("DMA started");

	return ret;
}
#endif /* CONFIG_ADC_STM32_DMA */

static int __maybe_unused check_buffer(const struct adc_sequence *sequence,
			     uint8_t active_channels)
{
	size_t needed_buffer_size;

	needed_buffer_size = active_channels * sizeof(adc_data_size_t);

	if (sequence->options) {
		needed_buffer_size *= (1 + sequence->options->extra_samplings);
	}

	if (sequence->buffer_size < needed_buffer_size) {
		LOG_ERR("Provided buffer is too small (%u/%u)",
				sequence->buffer_size, needed_buffer_size);
		return -ENOMEM;
	}

#if defined(CONFIG_ADC_STM32_DMA)
	/* Buffer is forced to be in non-cacheable SRAM region to avoid cache maintenance */
	if (!stm32_buf_in_nocache((uintptr_t)sequence->buffer, needed_buffer_size)) {
		LOG_ERR("Supplied buffer is not in a non-cacheable region.");
		return -EINVAL;
	}
#endif /* CONFIG_ADC_STM32_DMA */

	return 0;
}

/*
 * Enable ADC peripheral, and wait until ready if required by SOC.
 */
static int adc_stm32_enable(ADC_TypeDef *adc)
{
	if (LL_ADC_IsEnabled(adc) == 1UL) {
		return 0;
	}

#if !DT_HAS_COMPAT_STATUS_OKAY(st_stm32f1_adc) && !DT_HAS_COMPAT_STATUS_OKAY(st_stm32f4_adc)
	LL_ADC_ClearFlag_ADRDY(adc);
	LL_ADC_Enable(adc);

	/*
	 * Enabling ADC modules in many series may fail if they are
	 * still not stabilized, this will wait for a short time (about 1ms)
	 * to ensure ADC modules are properly enabled.
	 */
	if (!WAIT_FOR(LL_ADC_IsActiveFlag_ADRDY(adc) == 1, ADC_STM32_ADRDY_TIMEOUT_US,
		      k_busy_wait(ADC_STM32_POLL_INTERVAL_US))) {
		return -ETIMEDOUT;
	}
#else
	/*
	 * On STM32F1, F2, F37x, F4, F7 and L1, do not re-enable the ADC.
	 * On F1 and F37x if ADON holds 1 (LL_ADC_IsEnabled is true) and 1 is
	 * written, then conversion starts. That's not what is expected.
	 */
	LL_ADC_Enable(adc);
#endif

#ifdef LL_ADC_DELAY_TEMPSENSOR_BUFFER_STAB_US
	if ((LL_ADC_GetCommonPathInternalCh(STM32_ADC_COMMON_INSTANCE(adc)) &
	     LL_ADC_PATH_INTERNAL_TEMPSENSOR) != 0U) {
		/* The temperature sensor buffer needs to stabilize after enabling the ADC. */
		k_busy_wait(LL_ADC_DELAY_TEMPSENSOR_BUFFER_STAB_US);
	}
#endif

	return 0;
}

#ifdef CONFIG_ADC_STM32_INJECTED_CHANNELS
static void adc_stm32_start_inj_conversion(const struct device *dev)
{
	const struct adc_sub_stm32_cfg *config = dev->config;
	ADC_TypeDef *adc = config->base;

	LOG_DBG("Starting injected conversion");

#if !defined(CONFIG_SOC_SERIES_STM32F1X) && \
	!DT_HAS_COMPAT_STATUS_OKAY(st_stm32f4_adc)
	LL_ADC_INJ_StartConversion(adc);
#else
	LL_ADC_INJ_StartConversionSWStart(adc);
#endif
}
#endif /* CONFIG_ADC_STM32_INJECTED_CHANNELS */

static void adc_stm32_start_conversion(const struct device *dev)
{
	const struct adc_sub_stm32_cfg *config = dev->config;
	ADC_TypeDef *adc = config->base;

	LOG_DBG("Starting conversion");

#if !defined(CONFIG_SOC_SERIES_STM32F1X) && \
	!DT_HAS_COMPAT_STATUS_OKAY(st_stm32f4_adc)
	LL_ADC_REG_StartConversion(adc);
#else
	LL_ADC_REG_StartConversionSWStart(adc);
#endif
}

/* If force is true, this function will disable ADC peripheral (forcefully stopping on-going
 * conversions, if any), and wait until it is disabled before returning 0.
 * If force is false and there is no on-going conversion, the ADC will be disabled, and the
 * function will wait until it is disabled before returning 0.
 * If force is false but there is an on-going conversion, then the ADC won't be disabled, and the
 * function returns -EBUSY.
 */
static int adc_stm32_disable(ADC_TypeDef *adc, bool force)
{
	int err = 0;

	if (LL_ADC_IsEnabled(adc) != 1UL) {
		return 0;
	}

#if !DT_HAS_COMPAT_STATUS_OKAY(st_stm32f1_adc) && !DT_HAS_COMPAT_STATUS_OKAY(st_stm32f4_adc)
	if (LL_ADC_REG_IsConversionOngoing(adc)) {
		if (force) {
			LL_ADC_REG_StopConversion(adc);
			while (LL_ADC_REG_IsConversionOngoing(adc)) {
			}
		} else {
			err = -EBUSY;
		}
	}
#else
	if ((stm32_reg_read(&adc->SR) & LL_ADC_FLAG_STRT) == LL_ADC_FLAG_STRT && !force) {
		err = -EBUSY;
	}
#endif

#ifdef CONFIG_ADC_STM32_INJECTED_CHANNELS
#if !DT_HAS_COMPAT_STATUS_OKAY(st_stm32f1_adc) && !DT_HAS_COMPAT_STATUS_OKAY(st_stm32f4_adc)
	if (LL_ADC_INJ_IsConversionOngoing(adc)) {
		if (force) {
			LL_ADC_INJ_StopConversion(adc);
			while (LL_ADC_INJ_IsConversionOngoing(adc)) {
			}
		} else {
			err = -EBUSY;
		}
	}
#else
	if ((stm32_reg_read(&adc->SR) & LL_ADC_FLAG_JSTRT) == LL_ADC_FLAG_JSTRT && !force) {
		err = -EBUSY;
	}
#endif
#endif /* CONFIG_ADC_STM32_INJECTED_CHANNELS */

	if (err == 0) {
		LL_ADC_Disable(adc);
		/* Wait ADC is fully disabled so that we don't leave the driver into intermediate
		 * state which could prevent enabling the peripheral
		 */
		while (LL_ADC_IsEnabled(adc) == 1UL) {
		}
	}

	return err;
}

#if !DT_HAS_COMPAT_STATUS_OKAY(st_stm32f4_adc)

#define HAS_CALIBRATION

/* Number of ADC clock cycles to wait before of after starting calibration */
#if defined(LL_ADC_DELAY_CALIB_ENABLE_ADC_CYCLES)
#define ADC_DELAY_CALIB_ADC_CYCLES	LL_ADC_DELAY_CALIB_ENABLE_ADC_CYCLES
#elif defined(LL_ADC_DELAY_ENABLE_CALIB_ADC_CYCLES)
#define ADC_DELAY_CALIB_ADC_CYCLES	LL_ADC_DELAY_ENABLE_CALIB_ADC_CYCLES
#elif defined(LL_ADC_DELAY_DISABLE_CALIB_ADC_CYCLES)
#define ADC_DELAY_CALIB_ADC_CYCLES	LL_ADC_DELAY_DISABLE_CALIB_ADC_CYCLES
#endif

static void adc_stm32_calibration_delay(const struct device *dev)
{
	/*
	 * Calibration of F1 and F3 (ADC1_V2_5) must start two cycles after ADON
	 * is set.
	 * Other ADC modules have to wait for some cycles after calibration to
	 * be enabled.
	 */
	const struct adc_sub_stm32_cfg *config = dev->config;
	const struct device *const clk = DEVICE_DT_GET(STM32_CLOCK_CONTROL_NODE);
	uint32_t adc_rate, wait_cycles;

	const struct adc_stm32_clk_cfg *clk_cfg = adc_stm32_get_clk_cfg(config);

	if (clock_control_get_rate(clk, (clock_control_subsys_t)&clk_cfg->pclken, &adc_rate) < 0) {
		LOG_ERR("ADC clock rate get error.");
	}

	if (adc_rate == 0) {
		LOG_ERR("ADC Clock rate null");
		return;
	}
	wait_cycles = SystemCoreClock / adc_rate *
		      ADC_DELAY_CALIB_ADC_CYCLES;

	for (int i = wait_cycles; i >= 0; i--) {
	}
}

#if defined(CONFIG_SOC_SERIES_STM32N6X)
/* Number of ADC measurement during calibration procedure */
#define ADC_CALIBRATION_STEPS (8U)

static void adc_stm32_calibration_measure(ADC_TypeDef *adc,
					  uint32_t calib_type)
{
	uint32_t calib_step;
	int32_t calib_factor_avg;
	uint8_t done = 0;

	LL_ADC_StartCalibration(adc, calib_type);
	do {
		calib_factor_avg = 0;

		for (calib_step = 0; calib_step < ADC_CALIBRATION_STEPS; calib_step++) {
			LL_ADC_REG_StartConversion(adc);
			while (LL_ADC_REG_IsConversionOngoing(adc) != 0UL) {
			}

			calib_factor_avg += (int32_t)LL_ADC_REG_ReadConversionData32(adc);
		}

		/* Compute the average data */
		calib_factor_avg /= ADC_CALIBRATION_STEPS;

		if (calib_type == LL_ADC_DIFFERENTIAL_ENDED) {
			calib_factor_avg -= 0x7FF;
		}

		if ((calib_factor_avg <= 0) && (LL_ADC_IsCalibrationOffsetEnabled(adc) == 0UL)) {
			/* If average is below 0 and offset is disabled
			 * set offset and repeat measurements
			 */
			LL_ADC_EnableCalibrationOffset(adc);
		} else {
			LL_ADC_SetCalibrationFactor(adc, calib_type, (uint32_t)calib_factor_avg);
			done = 1;
		}
	} while (done == 0);
	LL_ADC_StopCalibration(adc);
}
#endif

static void adc_stm32_calibration_start(const struct device *dev, __maybe_unused bool single_ended)
{
	const struct adc_sub_stm32_cfg *config = dev->config;
	ADC_TypeDef *adc = config->base;
	__maybe_unused uint32_t calib_type;

#if defined(STM32_IN_ADC_SINGLE_ENDED)
#if defined(STM32_IN_ADC_DIFFERENTIAL_ENDED)
	calib_type = single_ended
		? STM32_IN_ADC_SINGLE_ENDED
		: STM32_IN_ADC_DIFFERENTIAL_ENDED;
#else /* STM32_IN_ADC_DIFFERENTIAL_ENDED */
	calib_type = STM32_IN_ADC_SINGLE_ENDED;
#endif /* STM32_IN_ADC_DIFFERENTIAL_ENDED */
#endif /* STM32_IN_ADC_SINGLE_ENDED */

#if defined(CONFIG_SOC_SERIES_STM32C5X) || \
	defined(STM32F3XX_ADC) || \
	defined(CONFIG_SOC_SERIES_STM32L4X) || \
	defined(CONFIG_SOC_SERIES_STM32L5X) || \
	defined(CONFIG_SOC_SERIES_STM32H5X) || \
	defined(CONFIG_SOC_SERIES_STM32H7PX) || \
	defined(CONFIG_SOC_SERIES_STM32H7RSX) || \
	defined(CONFIG_SOC_SERIES_STM32MP13X) || \
	defined(CONFIG_SOC_SERIES_STM32WBX) || \
	defined(CONFIG_SOC_SERIES_STM32G4X) || \
	defined(CONFIG_SOC_SERIES_STM32G5X)
	LL_ADC_StartCalibration(adc, calib_type);
#elif defined(CONFIG_SOC_SERIES_STM32C0X) || \
	defined(CONFIG_SOC_SERIES_STM32F0X) || \
	DT_HAS_COMPAT_STATUS_OKAY(st_stm32f1_adc) || \
	defined(CONFIG_SOC_SERIES_STM32G0X) || \
	defined(CONFIG_SOC_SERIES_STM32L0X) || \
	defined(CONFIG_SOC_SERIES_STM32U0X) || \
	defined(CONFIG_SOC_SERIES_STM32U3X) || \
	defined(CONFIG_SOC_SERIES_STM32WLX) || \
	defined(CONFIG_SOC_SERIES_STM32WBAX)
	LL_ADC_StartCalibration(adc);
#elif defined(CONFIG_SOC_SERIES_STM32U5X)
	if (adc != ADC4) {
		uint32_t dev_id = LL_DBGMCU_GetDeviceID();
		uint32_t rev_id = LL_DBGMCU_GetRevisionID();

		/* Some U5 implement an extended calibration to enhance ADC performance.
		 * It is not available for ADC4.
		 * It is available on all U5 except U575/585 (dev ID 482) revision X (rev ID 2001).
		 * The code below applies the procedure described in RM0456 in the ADC chapter:
		 * "Extended calibration mode"
		 */
		if ((dev_id != 0x482UL) && (rev_id != 0x2001UL)) {
			adc_stm32_enable(adc);
			stm32_reg_modify_bits(&adc->CR, ADC_CR_CALINDEX,
					      0x9UL << ADC_CR_CALINDEX_Pos);
			__DMB();
			stm32_reg_modify_bits(&adc->CALFACT2, 0xFFFFFF00UL, 0x03021100UL);
			__DMB();
			stm32_reg_set_bits(&adc->CALFACT, ADC_CALFACT_LATCH_COEF);
			adc_stm32_disable(adc, true);
		}
	}
	LL_ADC_StartCalibration(adc, LL_ADC_CALIB_OFFSET);
#elif defined(CONFIG_SOC_SERIES_STM32H7X)
	LL_ADC_StartCalibration(adc, LL_ADC_CALIB_OFFSET, calib_type);
#elif defined(CONFIG_SOC_SERIES_STM32N6X)
	adc_stm32_calibration_measure(adc, calib_type);
#elif !DT_HAS_COMPAT_STATUS_OKAY(st_stm32f4_adc)
#error "Missing calibration for this series"
#endif
	/* Make sure ADCAL is cleared before returning for proper operations
	 * on the ADC control register, for enabling the peripheral for example
	 */
	while (LL_ADC_IsCalibrationOnGoing(adc)) {
	}
}

static int adc_stm32_calibrate(const struct device *dev, bool force)
{
	const struct adc_sub_stm32_cfg *config = dev->config;
	ADC_TypeDef *adc = config->base;
	int err;

#if defined(CONFIG_ADC_STM32_DMA)
#if defined(CONFIG_SOC_SERIES_STM32C0X) || \
	defined(CONFIG_SOC_SERIES_STM32F0X) || \
	defined(CONFIG_SOC_SERIES_STM32G0X) || \
	defined(CONFIG_SOC_SERIES_STM32H7RSX) || \
	defined(CONFIG_SOC_SERIES_STM32L0X) || \
	defined(CONFIG_SOC_SERIES_STM32U0X) || \
	defined(CONFIG_SOC_SERIES_STM32WBAX) || \
	defined(CONFIG_SOC_SERIES_STM32WLX)
	/* Make sure DMA is disabled before starting calibration */
	adc_stm32_disable_dma_transfer(adc);
#elif defined(CONFIG_SOC_SERIES_STM32U5X)
	if (adc == ADC4) {
		/* Make sure DMA is disabled before starting calibration */
		adc_stm32_disable_dma_transfer(adc);
	}
#endif /* CONFIG_SOC_SERIES_* */
#endif /* CONFIG_ADC_STM32_DMA */

#if !DT_HAS_COMPAT_STATUS_OKAY(st_stm32f1_adc) && \
	!defined(CONFIG_SOC_SERIES_STM32N6X)
	err = adc_stm32_disable(adc, force);
	if (err < 0) {
		return err;
	}
	adc_stm32_calibration_start(dev, true);
	if (config->differential_channels_used) {
		adc_stm32_calibration_start(dev, false);
	}
	adc_stm32_calibration_delay(dev);
#endif /* !DT_HAS_COMPAT_STATUS_OKAY(st_stm32f1_adc) */

	err = adc_stm32_enable(adc);
	if (err < 0) {
		return err;
	}

#if DT_HAS_COMPAT_STATUS_OKAY(st_stm32f1_adc)
	adc_stm32_calibration_delay(dev);
	adc_stm32_calibration_start(dev, true);
#elif defined(CONFIG_SOC_SERIES_STM32N6X)
	uint32_t offset_required_single_end;

	adc_stm32_calibration_delay(dev);
	LL_ADC_DisableCalibrationOffset(adc);
	adc_stm32_calibration_start(dev, true);

	offset_required_single_end = LL_ADC_IsCalibrationOffsetEnabled(adc);

	if (config->differential_channels_used) {
		adc_stm32_calibration_start(dev, false);

		/* If calibration offset was enabled by differential-ended
		 * calibration, single-ended mode should be recalibrated with
		 * calibration offset enabled.
		 */
		if (offset_required_single_end != LL_ADC_IsCalibrationOffsetEnabled(adc)) {
			adc_stm32_calibration_start(dev, true);
		}
	}
#endif

#if defined(CONFIG_SOC_SERIES_STM32H7X) && \
	defined(CONFIG_CPU_CORTEX_M7)
	/*
	 * To ensure linearity the factory calibration values
	 * should be loaded on initialization.
	 */
	uint32_t channel_offset = 0U;
	uint32_t linear_calib_buffer = 0U;

	if (adc == ADC1) {
		channel_offset = 0UL;
	} else if (adc == ADC2) {
		channel_offset = 8UL;
	} else   /*Case ADC3*/ {
		channel_offset = 16UL;
	}
	/* Read factory calibration factors */
	for (uint32_t count = 0UL; count < ADC_LINEAR_CALIB_REG_COUNT; count++) {
		linear_calib_buffer = *(uint32_t *)(
			ADC_LINEAR_CALIB_REG_1_ADDR + channel_offset + count
		);

		LL_ADC_SetCalibrationLinearFactor(
			adc, LL_ADC_CALIB_LINEARITY_WORD1 << count,
			linear_calib_buffer
		);
	}
#endif /* CONFIG_SOC_SERIES_STM32H7X */

	return 0;
}
#endif /* !DT_HAS_COMPAT_STATUS_OKAY(st_stm32f4_adc) */

#if !defined(CONFIG_SOC_SERIES_STM32F0X) && \
	!defined(CONFIG_SOC_SERIES_STM32F1X) && \
	!defined(CONFIG_SOC_SERIES_STM32F3X) && \
	!DT_HAS_COMPAT_STATUS_OKAY(st_stm32f4_adc)

#define HAS_OVERSAMPLING

#if defined(LL_ADC_OVS_SHIFT_RIGHT_10)
#define MAX_OVS_SHIFT	10
#else
#define MAX_OVS_SHIFT	8
#endif

#define OVS_SHIFT(i, _)	CONCAT(LL_ADC_OVS_SHIFT_RIGHT_, UTIL_INC(i))
static const uint32_t table_oversampling_shift[] = {
	LL_ADC_OVS_SHIFT_NONE,
	LISTIFY(MAX_OVS_SHIFT, OVS_SHIFT, (,))
};

#if ADC_STM32_DT_ANY_INST_HAS_OVERSAMPLER_TYPE(OVERSAMPLER_MINIMAL)
#define OVS_RATIO(n)		LL_ADC_OVS_RATIO_##n
static const uint32_t table_oversampling_ratio[] = {
	0,
	OVS_RATIO(2),
	OVS_RATIO(4),
	OVS_RATIO(8),
	OVS_RATIO(16),
	OVS_RATIO(32),
	OVS_RATIO(64),
	OVS_RATIO(128),
	OVS_RATIO(256),
};
#endif

/*
 * Function to configure the oversampling scope. It is basically a wrapper over
 * LL_ADC_SetOverSamplingScope() which in addition stops the ADC if needed.
 */
static int adc_stm32_oversampling_scope(ADC_TypeDef *adc, uint32_t ovs_scope)
{
	int err;

	/* Setting OVS bits is conditioned to ADC state: ADC must be disabled
	 * or enabled without conversion on going : disable it, it will stop
	 */
	if (LL_ADC_GetOverSamplingScope(adc) == ovs_scope) {
		return 0;
	}

	err = adc_stm32_disable(adc, false);
	if (err == 0) {
		LL_ADC_SetOverSamplingScope(adc, ovs_scope);
	}

	return err;
}

/*
 * Function to configure the oversampling ratio and shift. It is basically a
 * wrapper over LL_ADC_SetOverSamplingRatioShift() which in addition stops the
 * ADC if needed.
 */
static int adc_stm32_oversampling_ratioshift(ADC_TypeDef *adc, uint32_t ratio, uint32_t shift)
{
	int err;

	/*
	 * setting OVS bits is conditioned to ADC state: ADC must be disabled
	 * or enabled without conversion on going : disable it, it will stop
	 */
	if ((LL_ADC_GetOverSamplingRatio(adc) == ratio)
	    && (LL_ADC_GetOverSamplingShift(adc) == shift)) {
		return 0;
	}

	err = adc_stm32_disable(adc, false);
	if (err == 0) {
		LL_ADC_ConfigOverSamplingRatioShift(adc, ratio, shift);
	}

	return err;
}

/*
 * Function to configure the oversampling ratio and shift using stm32 LL
 * ratio is directly the sequence->oversampling (a 2^n value)
 * shift is the corresponding LL_ADC_OVS_SHIFT_RIGHT_x constant
 */
static int adc_stm32_oversampling(const struct device *dev, uint8_t ratio)
{
	const struct adc_sub_stm32_cfg *config = dev->config;
	const struct adc_stm32_cfg *parent_config = adc_stm32_get_parent_cfg(config);
	ADC_TypeDef *adc = config->base;

	if (ratio == 0) {
		adc_stm32_oversampling_scope(adc, LL_ADC_OVS_DISABLE);
		return 0;
	} else if (ratio < ARRAY_SIZE(table_oversampling_shift)) {
		adc_stm32_oversampling_scope(adc, STM32_ADC_OVS_REG_CONTINUED);
	} else {
		LOG_ERR("Invalid oversampling");
		return -EINVAL;
	}

	uint32_t shift = table_oversampling_shift[ratio];

#if ADC_STM32_DT_ANY_INST_HAS_OVERSAMPLER_TYPE(OVERSAMPLER_MINIMAL)
	if (parent_config->oversampler_type == OVERSAMPLER_MINIMAL) {
		/* the LL function expects a value LL_ADC_OVS_RATIO_x */
		adc_stm32_oversampling_ratioshift(adc, table_oversampling_ratio[ratio], shift);
	}
#endif

#if ADC_STM32_DT_ANY_INST_HAS_OVERSAMPLER_TYPE(OVERSAMPLER_EXTENDED)
	if (parent_config->oversampler_type == OVERSAMPLER_EXTENDED) {
		/* the LL function expects a value from 1 to 1024 */
		adc_stm32_oversampling_ratioshift(adc, 1 << ratio, shift);
	}
#endif

	return 0;
}
#endif /* CONFIG_SOC_SERIES_STM32xxx */

#ifdef CONFIG_ADC_STM32_DMA
static void dma_callback(const struct device *dev, void *user_data,
			 uint32_t channel, int status)
{
	/* user_data directly holds the adc device */
	struct adc_sub_stm32_data *data = user_data;
#if !DT_HAS_COMPAT_STATUS_OKAY(st_stm32f1_adc) /* Avoid unused variables */
	const struct adc_sub_stm32_cfg *config = data->dev->config;
	ADC_TypeDef *adc = config->base;
#endif /* !DT_HAS_COMPAT_STATUS_OKAY(st_stm32f1_adc) */

	LOG_DBG("dma callback");

	if (channel == data->dma.channel) {
#if !DT_HAS_COMPAT_STATUS_OKAY(st_stm32f1_adc)
		if (LL_ADC_IsActiveFlag_OVR(adc)) {
			LL_ADC_ClearFlag_OVR(adc);
			LOG_ERR("ADC overrun error occurred. Reduce clock source frequency, "
				"increase prescaler value or increase sampling times.");
		}
#endif /* !DT_HAS_COMPAT_STATUS_OKAY(st_stm32f1_adc) */
		if (status >= 0) {
			data->samples_count = data->channel_count;
			data->buffer += data->channel_count;
			/* Stop the DMA engine, only to start it again when the callback returns
			 * ADC_ACTION_REPEAT or ADC_ACTION_CONTINUE, or the number of samples
			 * haven't been reached Starting the DMA engine is done
			 * within adc_context_start_sampling
			 */
			dma_stop(data->dma.dma_dev, data->dma.channel);
			/* No need to invalidate the cache because it's assumed that
			 * the address is in a non-cacheable SRAM region.
			 */
			adc_context_on_sampling_done(&data->ctx, dev);
		} else if (status < 0) {
			LOG_ERR("DMA sampling complete, but DMA reported error %d", status);
			data->dma_error = status;
#if !DT_HAS_COMPAT_STATUS_OKAY(st_stm32f1_adc) && !DT_HAS_COMPAT_STATUS_OKAY(st_stm32f4_adc)
			LL_ADC_REG_StopConversion(adc);
#endif
			dma_stop(data->dma.dma_dev, data->dma.channel);
			if (data->ctx.options.interval_us != 0U) {
				adc_context_disable_timer(&data->ctx);
			}
			adc_context_complete(&data->ctx, status);
		}
	}
}
#endif /* CONFIG_ADC_STM32_DMA */

static int set_resolution(const struct device *dev,
			  const struct adc_sequence *sequence)
{
	const struct adc_sub_stm32_cfg *config = dev->config;
	const struct adc_stm32_cfg *parent_config = adc_stm32_get_parent_cfg(config);
	__maybe_unused ADC_TypeDef *adc = config->base;
	int err = 0;
	int i;

	for (i = 0; i < parent_config->table_resolution_size; i++) {
		if (sequence->resolution == parent_config->table_raw_resolution[i]) {
			break;
		}
	}

	if (i == parent_config->table_resolution_size) {
		LOG_ERR("Invalid resolution");
		return -EINVAL;
	}

#if !DT_HAS_COMPAT_STATUS_OKAY(st_stm32f1_adc)
	if (LL_ADC_GetResolution(adc) != parent_config->table_ll_resolution[i]) {
		err = adc_stm32_disable(adc, false);
		if (err == 0) {
			LL_ADC_SetResolution(adc, parent_config->table_ll_resolution[i]);
		}
	}
#endif /* !DT_HAS_COMPAT_STATUS_OKAY(st_stm32f1_adc) */

	return err;
}

#if ADC_STM32_DT_ANY_INST_HAS_CHANNEL_PRESELECTION
static int adc_stm32_preselection_setup(const struct device *dev, uint32_t channel_id)
{
	const struct adc_sub_stm32_cfg *config = dev->config;
	const struct adc_stm32_cfg *parent_config = adc_stm32_get_parent_cfg(config);
	ADC_TypeDef *adc = config->base;
	uint32_t channel = STM32_ADC_DECIMAL_NB_TO_CHANNEL(channel_id);
	int err;
#ifdef STM32H72X_ADC
	volatile uint32_t *pcsel_reg = &adc->PCSEL_RES0;
#else /* STM32H72X_ADC */
	volatile uint32_t *pcsel_reg = &adc->PCSEL;
#endif /* STM32H72X_ADC */

	if (!parent_config->has_channel_preselection ||
	    (stm32_reg_read(pcsel_reg) & BIT(channel_id)) == BIT(channel_id)) {
		/* Nothing to configure */
		return 0;
	}

	err = adc_stm32_disable(adc, false);

	if (err == 0) {
		/* Each channel in the sequence must be previously enabled in PCSEL.
		 * This register controls the analog switch integrated in the IO level.
		 */
		LL_ADC_SetChannelPreselection(adc, channel);
	}

	return err;
}
#endif /* ADC_STM32_DT_ANY_INST_HAS_CHANNEL_PRESELECTION */

static int set_sequencer(const struct device *dev)
{
	const struct adc_sub_stm32_cfg *config = dev->config;
	const struct adc_stm32_cfg *parent_config = adc_stm32_get_parent_cfg(config);
	struct adc_sub_stm32_data *data = dev->data;
	ADC_TypeDef *adc = config->base;

	uint8_t channel_id;
	uint8_t channel_index = 0;
	uint32_t channels_mask = 0;

	/* Iterate over selected channels in bitmask keeping track of:
	 * - channel_index: ranging from 0 -> ( data->channel_count - 1 )
	 * - channel_id: ordinal position of channel in data->channels bitmask
	 */
	for (uint32_t channels = data->channels; channels;
		      channels &= ~BIT(channel_id), channel_index++) {
		channel_id = find_lsb_set(channels) - 1;

		uint32_t channel = STM32_ADC_DECIMAL_NB_TO_CHANNEL(channel_id);

		channels_mask |= channel;

#if ADC_STM32_DT_ANY_INST_HAS_SEQUENCER_TYPE(SEQUENCER_PROGRAMMABLE)
		if (parent_config->sequencer_type == SEQUENCER_PROGRAMMABLE) {
			LL_ADC_REG_SetSequencerRanks(adc, table_rank[channel_index], channel);
			LL_ADC_REG_SetSequencerLength(adc, table_seq_len[channel_index]);
		}
#endif /* ADC_STM32_DT_ANY_INST_HAS_SEQUENCER_TYPE(SEQUENCER_PROGRAMMABLE) */

#if ADC_STM32_DT_ANY_INST_HAS_CHANNEL_PRESELECTION && !defined(CONFIG_ADC_STM32_INJECTED_CHANNELS)
		int err = adc_stm32_preselection_setup(dev, channel_id);

		if (err < 0) {
			return err;
		}
#endif /* ADC_STM32_DT_ANY_INST_HAS_CHANNEL_PRESELECTION */
	}

#if ADC_STM32_DT_ANY_INST_HAS_SEQUENCER_TYPE(SEQUENCER_FIXED)
	if (parent_config->sequencer_type == SEQUENCER_FIXED) {
		LL_ADC_REG_SetSequencerChannels(adc, channels_mask);

#ifdef LL_ADC_FLAG_CCRDY
		/*
		 * After modifying sequencer it is mandatory to wait for the
		 * assertion of CCRDY flag
		 */
		while (LL_ADC_IsActiveFlag_CCRDY(adc) == 0) {
		}
		LL_ADC_ClearFlag_CCRDY(adc);
#endif /* LL_ADC_FLAG_CCRDY */
	}
#endif /* ADC_STM32_DT_ANY_INST_HAS_SEQUENCER_TYPE(SEQUENCER_FIXED) */

#if DT_HAS_COMPAT_STATUS_OKAY(st_stm32f1_adc) || \
	DT_HAS_COMPAT_STATUS_OKAY(st_stm32f4_adc)
	LL_ADC_SetSequencersScanMode(adc, LL_ADC_SEQ_SCAN_ENABLE);
#endif /* st_stm32f1_adc || st_stm32f4_adc */

	return 0;
}

#ifdef CONFIG_ADC_STM32_INJECTED_CHANNELS
static int set_inj_sequencer(const struct device *dev)
{
	const struct adc_sub_stm32_cfg *config = dev->config;
	struct adc_sub_stm32_data *data = dev->data;
	ADC_TypeDef *adc = config->base;
	uint32_t channels = data->inj_channels;
	uint8_t channel_count = data->inj_channel_count;

	/* For F1 and F4 compatibles, it is essential to configure the injected sequencer length
	 * first because the function LL_ADC_INJ_SetSequencerRanks uses this length to properly
	 * configure the ranks. Use this sequence on all SoCs for sake of simplicity.
	 */
	LL_ADC_INJ_SetSequencerLength(adc, table_inj_seq_len[channel_count - 1]);

	for (uint8_t i = 0; i < channel_count && channels != 0; i++) {
		uint8_t channel_id = find_lsb_set(channels) - 1;
		uint32_t channel = STM32_ADC_DECIMAL_NB_TO_CHANNEL(channel_id);

		LL_ADC_INJ_SetSequencerRanks(adc, table_inj_rank[i], channel);

		channels &= ~BIT(channel_id);
	}

#if DT_HAS_COMPAT_STATUS_OKAY(st_stm32f1_adc) || DT_HAS_COMPAT_STATUS_OKAY(st_stm32f4_adc)
	LL_ADC_SetSequencersScanMode(adc, LL_ADC_SEQ_SCAN_ENABLE);
#endif /* st_stm32f1_adc || st_stm32f4_adc */

	return 0;
}

static int start_inj_read(const struct device *dev, const struct adc_sequence *sequence)
{
	const struct adc_sub_stm32_cfg *config = dev->config;
	struct adc_sub_stm32_data *data = dev->data;
	ADC_TypeDef *adc = config->base;
	int err;

	data->inj_buffer = sequence->buffer;
	data->inj_channels = sequence->channels;
	data->inj_channel_count = POPCOUNT(data->inj_channels);

	if (data->inj_channel_count == 0) {
		LOG_ERR("No channels selected");
		return -EINVAL;
	}

	if (data->inj_channel_count > STM32_NB_INJECTED_CHANNELS) {
		LOG_ERR("Too many channels for injected sequencer. Max: %d",
			STM32_NB_INJECTED_CHANNELS);
		return -EINVAL;
	}

	err = check_buffer(sequence, data->inj_channel_count);
	if (err < 0) {
		LOG_ERR("ADC buffer error");
		return err;
	}

	err = set_resolution(dev, sequence);
	if (err < 0) {
		LOG_ERR("Error setting the ADC resolution");
		return err;
	}

	/* Configure the sequencer */
	err = set_inj_sequencer(dev);
	if (err < 0) {
		LOG_ERR("Error setting the ADC injected sequencer");
		return err;
	}

	adc_stm32_enable_internal_channels(dev, sequence->channels);

	adc_stm32_enable(adc);

	LL_ADC_EnableIT_JEOS(adc);

	adc_stm32_pm_policy_state_lock_get();
	adc_context_start_read(&data->inj_ctx, sequence);

	return adc_context_wait_for_completion(&data->inj_ctx);
}
#endif /* CONFIG_ADC_STM32_INJECTED_CHANNELS */

/*
 * Bind sequence channels, resolution, and oversampling into driver data and
 * ADC registers. Does not enable the ADC, IRQs, DMA, or adc_context.
 */
static int prepare_read(const struct device *dev, const struct adc_sequence *sequence)
{
	struct adc_sub_stm32_data *data = dev->data;
	uint8_t channel_count = POPCOUNT(sequence->channels);
	int err;

	if (channel_count == 0) {
		LOG_ERR("No channels selected");
		return -EINVAL;
	}

#if ADC_STM32_DT_ANY_INST_HAS_SEQUENCER_TYPE(SEQUENCER_PROGRAMMABLE)
	if (channel_count > ARRAY_SIZE(table_seq_len)) {
		LOG_ERR("Too many channels for sequencer. Max: %d", ARRAY_SIZE(table_seq_len));
		return -EINVAL;
	}
#endif /* ADC_STM32_DT_ANY_INST_HAS_SEQUENCER_TYPE(SEQUENCER_PROGRAMMABLE) */

#ifndef HAS_OVERSAMPLING
	if (sequence->oversampling) {
		LOG_ERR("Oversampling not supported");
		return -ENOTSUP;
	}
#endif /* !HAS_OVERSAMPLING */

	data->channels = sequence->channels;
	data->channel_count = channel_count;
	data->resolution = sequence->resolution;

	err = set_resolution(dev, sequence);
	if (err < 0) {
		LOG_ERR("Error setting the ADC resolution");
		return err;
	}

	err = set_sequencer(dev);
	if (err < 0) {
		LOG_ERR("Error setting the ADC sequencer");
		return err;
	}

#ifdef HAS_OVERSAMPLING
	err = adc_stm32_oversampling(dev, sequence->oversampling);
	if (err) {
		LOG_ERR("Error setting the ADC oversampler");
		return err;
	}
#endif /* HAS_OVERSAMPLING */

	adc_stm32_enable_internal_channels(dev, sequence->channels);

	return 0;
}

__maybe_unused static bool adc_stm32_reg_eoc_is_set(ADC_TypeDef *adc)
{
#if DT_HAS_COMPAT_STATUS_OKAY(st_stm32f1_adc)
	return LL_ADC_IsActiveFlag_EOS(adc) == 1;
#elif DT_HAS_COMPAT_STATUS_OKAY(st_stm32f4_adc)
	return LL_ADC_IsActiveFlag_EOCS(adc) == 1;
#else
	return LL_ADC_IsActiveFlag_EOC(adc) == 1;
#endif
}

__maybe_unused static void adc_stm32_reg_eoc_clear(ADC_TypeDef *adc)
{
#if DT_HAS_COMPAT_STATUS_OKAY(st_stm32f1_adc)
	LL_ADC_ClearFlag_EOS(adc);
#elif DT_HAS_COMPAT_STATUS_OKAY(st_stm32f4_adc)
	LL_ADC_ClearFlag_EOCS(adc);
#else
	LL_ADC_ClearFlag_EOC(adc);
#endif
}

__maybe_unused static void adc_stm32_enable_eoc_it(ADC_TypeDef *adc)
{
#if DT_HAS_COMPAT_STATUS_OKAY(st_stm32f4_adc)
	LL_ADC_EnableIT_EOCS(adc);
#elif DT_HAS_COMPAT_STATUS_OKAY(st_stm32f1_adc)
	LL_ADC_EnableIT_EOS(adc);
#else
	LL_ADC_EnableIT_EOC(adc);
#endif
}

__maybe_unused static void adc_stm32_disable_eoc_it(ADC_TypeDef *adc)
{
#if DT_HAS_COMPAT_STATUS_OKAY(st_stm32f4_adc)
	LL_ADC_DisableIT_EOCS(adc);
#elif DT_HAS_COMPAT_STATUS_OKAY(st_stm32f1_adc)
	LL_ADC_DisableIT_EOS(adc);
#else
	LL_ADC_DisableIT_EOC(adc);
#endif
}

#ifdef CONFIG_ADC_STM32_VREFINT_CALIBRATE
static int adc_stm32_convert_poll(const struct device *dev, uint16_t *raw)
{
	const struct adc_sub_stm32_cfg *config = dev->config;
	ADC_TypeDef *adc = config->base;
	int err;

	adc_stm32_disable_eoc_it(adc);
#ifdef CONFIG_ADC_STM32_DMA
	adc_stm32_disable_dma_transfer(adc);
#endif

	err = adc_stm32_enable(adc);
	if (err != 0) {
		return err;
	}

	adc_stm32_reg_eoc_clear(adc);
	adc_stm32_start_conversion(dev);

	if (!WAIT_FOR(adc_stm32_reg_eoc_is_set(adc), ADC_STM32_EOC_TIMEOUT_US,
		      k_busy_wait(ADC_STM32_POLL_INTERVAL_US))) {
		return -EIO;
	}

	*raw = (uint16_t)LL_ADC_REG_ReadConversionData32(adc);
	return 0;
}

struct adc_stm32_smpr_save {
	int8_t acq_time_index[2];
	uint32_t common[2];
	uint32_t channel_smpr;
};

static int adc_stm32_sampling_time_setup(const struct device *dev, uint8_t id, uint16_t acq_time);
static void adc_stm32_sampling_time_save(const struct device *dev, uint8_t channel_id,
					 struct adc_stm32_smpr_save *save);
static void adc_stm32_sampling_time_restore(const struct device *dev, uint8_t channel_id,
					    const struct adc_stm32_smpr_save *save);

static int adc_stm32_vrefint_measure(const struct device *dev)
{
	const struct adc_sub_stm32_cfg *cfg = dev->config;
	struct adc_stm32_smpr_save smpr_save;
	struct adc_sub_stm32_data *data = dev->data;
	bool vrefint_enabled = (data->internal_channel_mask & BIT(STM32_ADC_INPUT_VREFINT)) != 0U;
	uint16_t raw = 0;
	uint16_t vrefint_cal = 0;
	uint16_t vref_mv;
	int err = 0;

#ifdef CONFIG_ADC_STM32_VREFINT_CALIB_VIA_NVMEM
	err = nvmem_cell_read(&cfg->vrefint_cal_cell, &vrefint_cal, 0, sizeof(vrefint_cal));

	if (err < 0) {
		LOG_ERR("Failed to read VREFINT calibration data: %d", err);
		return err;
	}
#else
	if (IS_ENABLED(CONFIG_HAS_STM32_UNCACHED_ACCESS_ONLY_OTP)) {
		sys_cache_instr_disable();
	}

	vrefint_cal = *cfg->vrefint_cal_ptr;

	if (IS_ENABLED(CONFIG_HAS_STM32_UNCACHED_ACCESS_ONLY_OTP)) {
		sys_cache_instr_enable();
	}
#endif

	const struct adc_sequence meas_seq = {
		.channels = BIT(cfg->vrefint_channel),
		.resolution = STM32_VREFINT_MEAS_RES,
	};

	adc_stm32_sampling_time_save(dev, cfg->vrefint_channel, &smpr_save);

	data->acq_time_index[0] = -1;
	data->acq_time_index[1] = -1;

	err = adc_stm32_sampling_time_setup(dev, cfg->vrefint_channel, ADC_ACQ_TIME_MAX);
	if (err != 0) {
		goto restore_sampling_time;
	}

	err = prepare_read(dev, &meas_seq);
	if (err != 0) {
		goto restore_sampling_time;
	}

#if ADC_STM32_DT_ANY_INST_HAS_CHANNEL_PRESELECTION
	err = adc_stm32_preselection_setup(dev, cfg->vrefint_channel);
	if (err != 0) {
		goto restore_sampling_time;
	}
#endif

	adc_stm32_set_internal_channel(dev, STM32_ADC_INPUT_VREFINT);

	err = adc_stm32_convert_poll(dev, &raw);
	if (err != 0) {
		goto disable_path;
	}

	if (raw == 0U) {
		err = -ENODATA;
		goto disable_path;
	}

	int32_t numerator = cfg->vrefint_cal_mv * (vrefint_cal >> cfg->vrefint_cal_shift);

	vref_mv = (uint16_t)(numerator / raw);

	k_mutex_lock(&stm32_adc_vref_lock, K_FOREVER);
	stm32_adc_vref.mv = vref_mv;
	stm32_adc_vref.valid = true;
	k_mutex_unlock(&stm32_adc_vref_lock);

disable_path:
	/* Keep the path if already enabled, or if the injected Vref sensor needs it permanently
	 * (the reference taken here is then held on purpose, at most once per ADC).
	 */
	if (!IS_ENABLED(CONFIG_STM32_VREF_INJECTED) && !vrefint_enabled) {
		struct adc_stm32_data *parent_data = cfg->parent->data;

		adc_stm32_clear_common_internal_channel(dev, LL_ADC_PATH_INTERNAL_VREFINT,
							&parent_data->vref_refcounter);
		data->internal_channel_mask &= ~BIT(STM32_ADC_INPUT_VREFINT);
	}

restore_sampling_time:
	adc_stm32_sampling_time_restore(dev, cfg->vrefint_channel, &smpr_save);
	return err;
}

#endif /* CONFIG_ADC_STM32_VREFINT_CALIBRATE */

static int start_read(const struct device *dev, const struct adc_sequence *sequence)
{
	const struct adc_sub_stm32_cfg *config = dev->config;
	struct adc_sub_stm32_data *data = dev->data;
	ADC_TypeDef *adc = config->base;
	__maybe_unused uint8_t channel_count = POPCOUNT(sequence->channels);
	int err;

#if DT_HAS_COMPAT_STATUS_OKAY(st_stm32f1_adc) && !defined(CONFIG_ADC_STM32_DMA)
	/* Multiple samplings is only supported with DMA for F1 */
	if (channel_count > 1) {
		LOG_ERR("Without DMA, this device only supports single channel sampling");
		return -EINVAL;
	}
#endif /* DT_HAS_COMPAT_STATUS_OKAY(st_stm32f1_adc) && !CONFIG_ADC_STM32_DMA */

#ifndef CONFIG_ADC_STREAM
	/*
	 * In streaming mode the application does not provide a buffer in the
	 * sequence: sample data is written to a buffer allocated from the RTIO
	 * mempool inside the ISR. Skip the sequence buffer validation here.
	 */
	err = check_buffer(sequence, channel_count);
	if (err) {
		LOG_ERR("ADC buffer error");
		return err;
	}
#endif /* !CONFIG_ADC_STREAM */

	if (sequence->calibrate) {
#if defined(HAS_CALIBRATION)
		err = adc_stm32_calibrate(dev, false);
		if (err < 0) {
			LOG_ERR("Calibration error");
			return err;
		}
#endif /* HAS_CALIBRATION */
#ifdef CONFIG_ADC_STM32_VREFINT_CALIBRATE
		if (adc_stm32_is_vrefint_owner(dev)) {
			err = adc_stm32_vrefint_measure(dev);
			if (err < 0) {
				LOG_WRN("VREFINT measure failed (%d)", err);
			}
		}
#endif /* CONFIG_ADC_STM32_VREFINT_CALIBRATE */
#if !defined(HAS_CALIBRATION) && !defined(CONFIG_ADC_STM32_VREFINT_CALIBRATE)
		LOG_ERR("Calibration not supported");
		return -ENOTSUP;
#endif
	}

	data->buffer = sequence->buffer;
	data->samples_count = 0;

	err = prepare_read(dev, sequence);
	if (err < 0) {
		return err;
	}

	/*
	 * Make sure the ADC is enabled as it might have been disabled earlier
	 * to set the resolution, to set the oversampling or to perform the
	 * calibration.
	 */
	adc_stm32_enable(adc);

#if !DT_HAS_COMPAT_STATUS_OKAY(st_stm32f1_adc)
	LL_ADC_ClearFlag_OVR(adc);
#endif /* !DT_HAS_COMPAT_STATUS_OKAY(st_stm32f1_adc) */

#if !defined(CONFIG_ADC_STM32_DMA)
#if DT_HAS_COMPAT_STATUS_OKAY(st_stm32f4_adc)
	/* Trigger an ISR after each sampling (not just end of sequence) */
	LL_ADC_REG_SetFlagEndOfConversion(adc, LL_ADC_REG_FLAG_EOC_UNITARY_CONV);
#endif
	adc_stm32_enable_eoc_it(adc);
#endif /* CONFIG_ADC_STM32_DMA */

	adc_stm32_pm_policy_state_lock_get();
#ifdef CONFIG_ADC_STREAM
	data->ctx.asynchronous = true;
	adc_context_start_sampling(&data->ctx);
#else /* CONFIG_ADC_STREAM */
	/* This call will start the DMA */
	adc_context_start_read(&data->ctx, sequence);
#endif /* CONFIG_ADC_STREAM */

	int result = adc_context_wait_for_completion(&data->ctx);

#ifdef CONFIG_ADC_STM32_DMA
	/* check if there's anything wrong with dma start */
	result = (data->dma_error ? data->dma_error : result);
#endif

	return result;
}

static void adc_context_start_sampling(struct adc_context *ctx)
{
#ifdef CONFIG_ADC_STM32_INJECTED_CHANNELS
	if (ctx->sequence.priority == STM32_INJ_SEQ_PRIORITY) {
		struct adc_sub_stm32_data *inj_data =
			CONTAINER_OF(ctx, struct adc_sub_stm32_data, inj_ctx);
		const struct device *inj_dev = inj_data->dev;

		adc_stm32_start_inj_conversion(inj_dev);
		return;
	}
#endif /* CONFIG_ADC_STM32_INJECTED_CHANNELS */

	struct adc_sub_stm32_data *data = CONTAINER_OF(ctx, struct adc_sub_stm32_data, ctx);
	const struct device *dev = data->dev;
	const struct adc_sub_stm32_cfg *config = dev->config;
	__maybe_unused ADC_TypeDef *adc = config->base;

	data->repeat_buffer = data->buffer;

#ifdef CONFIG_ADC_STM32_DMA
#if DT_HAS_COMPAT_STATUS_OKAY(st_stm32f4_adc)
	/* Make sure DMA bit of ADC register CR2 is set to 0 before starting a DMA transfer */
	adc_stm32_disable_dma_transfer(adc);
#endif
	adc_stm32_dma_start(dev, data->buffer, data->channel_count);
#endif
	adc_stm32_start_conversion(dev);
}

static void adc_context_update_buffer_pointer(struct adc_context *ctx,
					      bool repeat_sampling)
{
	struct adc_sub_stm32_data *data = CONTAINER_OF(ctx, struct adc_sub_stm32_data, ctx);

	if (repeat_sampling) {
		data->buffer = data->repeat_buffer;
	}
}

#if !defined(CONFIG_ADC_STM32_DMA) || defined(CONFIG_ADC_STM32_INJECTED_CHANNELS)
static void adc_stm32_isr(const struct device *dev)
{
	struct adc_sub_stm32_data *data = dev->data;
	const struct adc_sub_stm32_cfg *config = dev->config;
	ADC_TypeDef *adc = config->base;

#if !DT_HAS_COMPAT_STATUS_OKAY(st_stm32f1_adc)
	if (LL_ADC_IsActiveFlag_OVR(adc)) {
		LL_ADC_ClearFlag_OVR(adc);
		LOG_ERR("ADC overrun error occurred. Use DMA, reduce clock source frequency, "
			"increase prescaler value or increase sampling times.");
	}
#endif /* !DT_HAS_COMPAT_STATUS_OKAY(st_stm32f1_adc) */

#ifdef CONFIG_ADC_STM32_INJECTED_CHANNELS
	if (LL_ADC_IsActiveFlag_JEOS(adc) == 1) {
		LL_ADC_ClearFlag_JEOS(adc);
		for (uint8_t i = 0; i < data->inj_channel_count; i++) {
			*data->inj_buffer++ = LL_ADC_INJ_ReadConversionData32(adc,
							   table_inj_rank[i]);
		}

		adc_context_on_sampling_done(&data->inj_ctx, dev);
	}
#endif /* CONFIG_ADC_STM32_INJECTED_CHANNELS */

	if (adc_stm32_reg_eoc_is_set(adc)) {

#ifndef CONFIG_ADC_STREAM
		*data->buffer++ = LL_ADC_REG_ReadConversionData32(adc);
		/* ISR is triggered after each conversion, and at the end-of-sequence. */
		if (++data->samples_count == data->channel_count) {
			data->samples_count = 0;
			adc_context_on_sampling_done(&data->ctx, dev);
		}
#else /* CONFIG_ADC_STREAM */
		const struct adc_driver_api *api = DEVICE_API_GET(adc, dev);
		const size_t read_size = sizeof(struct adc_stm32_rtio_data) +
					 data->channel_count * sizeof(adc_data_size_t);
		adc_data_size_t *read_buf;
		uint8_t *buf;
		uint32_t buf_len;

		/* The ISR runs once per conversion and each one needs the buffer.
		 * A mempool buffer is held by the iodev_sqe, not by the sqe, so it
		 * cannot be read back from sqe.rx.buf later.
		 */
		if (rtio_sqe_rx_buf(data->sqe, read_size, read_size, &buf, &buf_len) != 0) {
			rtio_iodev_sqe_err(data->sqe, -ENOMEM);
			return;
		}

		if (data->samples_count == 0U) {
			struct adc_stm32_rtio_data *hdr = (struct adc_stm32_rtio_data *)buf;

			hdr->timestamp = k_ticks_to_ns_floor64(k_uptime_ticks());
#ifdef CONFIG_ADC_STM32_VREFINT_CALIBRATE
			/* ISR: do not take stm32_adc_vref_lock. */
			hdr->vref_mv = stm32_adc_vref.valid ? stm32_adc_vref.mv : api->ref_internal;
#else
			hdr->vref_mv = api->ref_internal;
#endif
			hdr->res = data->resolution;
			hdr->channel_count = data->channel_count;
		}

		read_buf = (adc_data_size_t *)(buf + sizeof(struct adc_stm32_rtio_data) +
					       data->samples_count * sizeof(adc_data_size_t));

		*read_buf = LL_ADC_REG_ReadConversionData32(adc);

		if (++data->samples_count == data->channel_count) {
			data->samples_count = 0;
			adc_context_on_sampling_done(&data->ctx, dev);
			rtio_iodev_sqe_ok(data->sqe, 0);
		}
#endif /* CONFIG_ADC_STREAM */
	}

	LOG_DBG("%s ISR triggered.", dev->name);
}
#endif /* !CONFIG_ADC_STM32_DMA */



static void adc_context_on_complete(struct adc_context *ctx, int status)
{
	struct adc_sub_stm32_data *data = CONTAINER_OF(ctx, struct adc_sub_stm32_data, ctx);
	const struct adc_sub_stm32_cfg *config = data->dev->config;
	__maybe_unused const struct adc_stm32_cfg *parent_config = adc_stm32_get_parent_cfg(config);
	__maybe_unused ADC_TypeDef *adc = config->base;

	ARG_UNUSED(status);

	/* Put policy lock taken when the read started and held across all of its samplings */
	adc_stm32_pm_policy_state_lock_put();

#ifndef CONFIG_ADC_STM32_INJECTED_CHANNELS
	/* Reset acquisition time used for the sequence */
	data->acq_time_index[0] = -1;
	data->acq_time_index[1] = -1;

#if ADC_STM32_DT_ANY_INST_HAS_CHANNEL_PRESELECTION
	if (parent_config->has_channel_preselection) {
		/* Reset channel preselection register */
#ifdef STM32H72X_ADC
		stm32_reg_write(&adc->PCSEL_RES0, 0U);
#else /* STM32H72X_ADC */
		stm32_reg_write(&adc->PCSEL, 0U);
#endif /* STM32H72X_ADC */
	}
#endif /* ADC_STM32_DT_ANY_INST_HAS_CHANNEL_PRESELECTION */

	adc_stm32_clear_internal_channels(data->dev);

#endif /* CONFIG_ADC_STM32_INJECTED_CHANNELS */
}

static int adc_stm32_read(const struct device *dev,
			  const struct adc_sequence *sequence,
			  struct k_poll_signal *async_sig,
			  bool asynchronous)
{
	struct adc_sub_stm32_data *data = dev->data;
	int error;
	struct adc_context *ctx;
	int (*read_fn)(const struct device *dev, const struct adc_sequence *sequence);

#ifdef CONFIG_ADC_STM32_INJECTED_CHANNELS
	const struct adc_sub_stm32_cfg *config = dev->config;
	const struct adc_stm32_cfg *parent_config = adc_stm32_get_parent_cfg(config);
	bool is_injected;

	if (sequence->priority == STM32_REG_SEQ_PRIORITY) {
		is_injected = false;
	} else if (sequence->priority == STM32_INJ_SEQ_PRIORITY) {
		if (!parent_config->has_injected_support) {
			LOG_ERR("Injected channels are not available on this ADC instance");
			return -ENOTSUP;
		}
		is_injected = true;
	} else {
		LOG_ERR("Sequence priority %d is invalid", sequence->priority);
		return -EINVAL;
	}
	ctx = is_injected ? &data->inj_ctx : &data->ctx;
	read_fn = is_injected ? start_inj_read : start_read;
#else /* CONFIG_ADC_STM32_INJECTED_CHANNELS */
	ctx = &data->ctx;
	read_fn = start_read;
#endif /* CONFIG_ADC_STM32_INJECTED_CHANNELS */

	adc_context_lock(ctx, asynchronous, async_sig);
	error = read_fn(dev, sequence);
	adc_context_release(ctx, error);

	return error;
}

static int adc_stm32_read_sync(const struct device *dev, const struct adc_sequence *sequence)
{
	return adc_stm32_read(dev, sequence, NULL, false);
}

#ifdef CONFIG_ADC_ASYNC
static int adc_stm32_read_async(const struct device *dev,
				 const struct adc_sequence *sequence,
				 struct k_poll_signal *async)
{
	return adc_stm32_read(dev, sequence, async, true);
}
#endif

static int adc_stm32_sampling_time_check(const struct device *dev, uint16_t acq_time)
{
	const struct adc_sub_stm32_cfg *config = dev->config;
	const struct adc_stm32_cfg *parent_config = adc_stm32_get_parent_cfg(config);

	if (acq_time == ADC_ACQ_TIME_DEFAULT) {
		return 0;
	}

	if (acq_time == ADC_ACQ_TIME_MAX) {
		return STM32_NB_SAMPLING_TIME - 1;
	}

	if (ADC_ACQ_TIME_UNIT(acq_time) != ADC_ACQ_TIME_TICKS) {
		LOG_ERR("Acquisition time expected in ticks only");
		return -EINVAL;
	}

	for (int i = 0; i < STM32_NB_SAMPLING_TIME; i++) {
		if (acq_time == ADC_ACQ_TIME(ADC_ACQ_TIME_TICKS,
					     parent_config->sampling_time_table[i])) {
			return i;
		}
	}

	LOG_ERR("Sampling time value not supported.");
	return -EINVAL;
}

static int adc_stm32_sampling_time_setup(const struct device *dev, uint8_t id,
					 uint16_t acq_time)
{
	const struct adc_sub_stm32_cfg *config = dev->config;
	const struct adc_stm32_cfg *parent_config = adc_stm32_get_parent_cfg(config);
	ADC_TypeDef *adc = config->base;
	__maybe_unused struct adc_sub_stm32_data *data = dev->data;

	int acq_time_index;

	acq_time_index = adc_stm32_sampling_time_check(dev, acq_time);
	if (acq_time_index < 0) {
		return acq_time_index;
	}

	/*
	 * For all series we use the fact that the macros LL_ADC_SAMPLINGTIME_*
	 * that should be passed to the set functions are all coded on 3 bits
	 * with 0 shift (ie 0 to 7). So acq_time_index is equivalent to the
	 * macro we would use for the desired sampling time.
	 */
	switch (parent_config->num_sampling_time_common_channels) {
	case 0:
#if ADC_STM32_DT_ANY_INST_HAS_NUM_COMMON_SAMPLING_TIME_CHANNELS(0)
		LL_ADC_SetChannelSamplingTime(adc,
					      STM32_ADC_DECIMAL_NB_TO_CHANNEL(id),
					      (uint32_t)acq_time_index);
#endif
		break;
	case 1:
#if ADC_STM32_DT_ANY_INST_HAS_NUM_COMMON_SAMPLING_TIME_CHANNELS(1)
		/* Only one sampling time can be selected for all channels.
		 * The first one we find is used, all others must match.
		 */
		if ((data->acq_time_index[0] == -1) ||
			(acq_time_index == data->acq_time_index[0])) {
			/* Reg is empty or value matches */
			data->acq_time_index[0] = acq_time_index;
			LL_ADC_SetSamplingTimeCommonChannels(adc,
							     (uint32_t)acq_time_index);
		} else {
			/* Reg is used and value does not match */
			LOG_ERR("Multiple sampling times not supported. "
				"Previously configured sampling time remain reserved until the "
				"next ADC read.");
			return -EINVAL;
		}
#endif
		break;
	case 2:
#if ADC_STM32_DT_ANY_INST_HAS_NUM_COMMON_SAMPLING_TIME_CHANNELS(2)
		/* Two different sampling times can be selected for all channels.
		 * The first two we find are used, all others must match either one.
		 */
		if ((data->acq_time_index[0] == -1) ||
			(acq_time_index == data->acq_time_index[0])) {
			/* 1st reg is empty or value matches 1st reg */
			data->acq_time_index[0] = acq_time_index;
			LL_ADC_SetChannelSamplingTime(adc,
						      STM32_ADC_DECIMAL_NB_TO_CHANNEL(id),
						      LL_ADC_SAMPLINGTIME_COMMON_1);
			LL_ADC_SetSamplingTimeCommonChannels(adc,
							     LL_ADC_SAMPLINGTIME_COMMON_1,
							     (uint32_t)acq_time_index);
		} else if ((data->acq_time_index[1] == -1) ||
			(acq_time_index == data->acq_time_index[1])) {
			/* 2nd reg is empty or value matches 2nd reg */
			data->acq_time_index[1] = acq_time_index;
			LL_ADC_SetChannelSamplingTime(adc,
						      STM32_ADC_DECIMAL_NB_TO_CHANNEL(id),
						      LL_ADC_SAMPLINGTIME_COMMON_2);
			LL_ADC_SetSamplingTimeCommonChannels(adc,
							     LL_ADC_SAMPLINGTIME_COMMON_2,
							     (uint32_t)acq_time_index);
		} else {
			/* Both regs are used, value does not match any of them */
			LOG_ERR("Only two different sampling times supported. "
				"Previously configured sampling times remain reserved until the "
				"next ADC read.");
			return -EINVAL;
		}
#endif
		break;
	default:
		LOG_ERR("Number of common sampling time channels not supported");
		return -EINVAL;
	}
	return 0;
}

#if ADC_STM32_DT_ANY_INST_HAS_DIFFERENTIAL_SUPPORT
static int set_channel_differential_mode(ADC_TypeDef *adc, uint8_t channel_id, bool differential)
{
	const uint32_t mode = differential
		? STM32_IN_ADC_DIFFERENTIAL_ENDED
		: STM32_IN_ADC_SINGLE_ENDED;
	const uint32_t channel = STM32_ADC_DECIMAL_NB_TO_CHANNEL(channel_id);
	uint32_t current_mode = LL_ADC_GetChannelSingleDiff(adc, channel);
	int err;

	/* The ADC must be disabled to change the single ended / differential mode setting. The
	 * disable / re-enable cycle can take some time, so avoid doing this if the channel is
	 * already set to the correct mode.
	 */
	if ((current_mode != 0U && mode == STM32_IN_ADC_DIFFERENTIAL_ENDED) ||
	    (current_mode == 0U && mode == STM32_IN_ADC_SINGLE_ENDED)) {
		return 0;
	}

	err = adc_stm32_disable(adc, false);
	if (err < 0) {
		return err;
	}

	LL_ADC_SetChannelSingleDiff(adc, channel, mode);
	adc_stm32_enable(adc);

	return 0;
}
#endif /* ADC_STM32_DT_ANY_INST_HAS_DIFFERENTIAL_SUPPORT */

#ifdef CONFIG_ADC_STM32_VREFINT_CALIBRATE
static void adc_stm32_sampling_time_save(const struct device *dev, uint8_t channel_id,
					 struct adc_stm32_smpr_save *save)
{
	const struct adc_sub_stm32_cfg *config = dev->config;
	const struct adc_stm32_cfg *parent_config = adc_stm32_get_parent_cfg(config);
	struct adc_sub_stm32_data *data = dev->data;
	ADC_TypeDef *adc = config->base;
	__maybe_unused uint32_t channel = STM32_ADC_DECIMAL_NB_TO_CHANNEL(channel_id);

	save->acq_time_index[0] = data->acq_time_index[0];
	save->acq_time_index[1] = data->acq_time_index[1];
	save->common[0] = 0;
	save->common[1] = 0;
	save->channel_smpr = 0;

	switch (parent_config->num_sampling_time_common_channels) {
	case 0:
#if ADC_STM32_DT_ANY_INST_HAS_NUM_COMMON_SAMPLING_TIME_CHANNELS(0)
		save->channel_smpr = LL_ADC_GetChannelSamplingTime(adc, channel);
#endif
		break;
	case 1:
#if ADC_STM32_DT_ANY_INST_HAS_NUM_COMMON_SAMPLING_TIME_CHANNELS(1)
		save->common[0] = LL_ADC_GetSamplingTimeCommonChannels(adc);
#endif
		break;
	case 2:
#if ADC_STM32_DT_ANY_INST_HAS_NUM_COMMON_SAMPLING_TIME_CHANNELS(2)
		save->common[0] =
			LL_ADC_GetSamplingTimeCommonChannels(adc, LL_ADC_SAMPLINGTIME_COMMON_1);
		save->common[1] =
			LL_ADC_GetSamplingTimeCommonChannels(adc, LL_ADC_SAMPLINGTIME_COMMON_2);
		save->channel_smpr = LL_ADC_GetChannelSamplingTime(adc, channel);
#endif
		break;
	default:
		break;
	}
}

static void adc_stm32_sampling_time_restore(const struct device *dev, uint8_t channel_id,
					    const struct adc_stm32_smpr_save *save)
{
	const struct adc_sub_stm32_cfg *config = dev->config;
	const struct adc_stm32_cfg *parent_config = adc_stm32_get_parent_cfg(config);
	struct adc_sub_stm32_data *data = dev->data;
	ADC_TypeDef *adc = config->base;
	__maybe_unused uint32_t channel = STM32_ADC_DECIMAL_NB_TO_CHANNEL(channel_id);

	data->acq_time_index[0] = save->acq_time_index[0];
	data->acq_time_index[1] = save->acq_time_index[1];

	switch (parent_config->num_sampling_time_common_channels) {
	case 0:
#if ADC_STM32_DT_ANY_INST_HAS_NUM_COMMON_SAMPLING_TIME_CHANNELS(0)
		LL_ADC_SetChannelSamplingTime(adc, channel, save->channel_smpr);
#endif
		break;
	case 1:
#if ADC_STM32_DT_ANY_INST_HAS_NUM_COMMON_SAMPLING_TIME_CHANNELS(1)
		LL_ADC_SetSamplingTimeCommonChannels(adc, save->common[0]);
#endif
		break;
	case 2:
#if ADC_STM32_DT_ANY_INST_HAS_NUM_COMMON_SAMPLING_TIME_CHANNELS(2)
		LL_ADC_SetSamplingTimeCommonChannels(adc, LL_ADC_SAMPLINGTIME_COMMON_1,
						     save->common[0]);
		LL_ADC_SetSamplingTimeCommonChannels(adc, LL_ADC_SAMPLINGTIME_COMMON_2,
						     save->common[1]);
		LL_ADC_SetChannelSamplingTime(adc, channel, save->channel_smpr);
#endif
		break;
	default:
		break;
	}
}
#endif /* CONFIG_ADC_STM32_VREFINT_CALIBRATE */

static int adc_stm32_channel_setup(const struct device *dev,
				   const struct adc_channel_cfg *channel_cfg)
{
	const struct adc_sub_stm32_cfg *config = dev->config;
	const struct adc_stm32_cfg *parent_config = adc_stm32_get_parent_cfg(config);
	struct adc_sub_stm32_data *data = dev->data;
	__maybe_unused ADC_TypeDef *adc = config->base;
	int err = 0;

	adc_context_lock(&data->ctx, false, NULL);

	if (!parent_config->has_differential_support) {
		if (channel_cfg->differential) {
			LOG_ERR("Differential channels not supported on this ADC");
			err = -EINVAL;
			goto release;
		}
	}
#if ADC_STM32_DT_ANY_INST_HAS_DIFFERENTIAL_SUPPORT
	else if (channel_cfg->differential && !config->differential_channels_used) {
		/* At least one channel must be set to differential mode in the devicetree
		 * to cause a differential calibration to be performed during init.
		 */
		LOG_ERR("Differential calibration not done, cannot use differential mode");
		err = -EINVAL;
		goto release;
	}

	err = set_channel_differential_mode(adc, channel_cfg->channel_id,
					    channel_cfg->differential);
	if (err != 0) {
		LOG_ERR("Error setting differential channel");
		goto release;
	}
#endif /* ADC_STM32_DT_ANY_INST_HAS_DIFFERENTIAL_SUPPORT */

	if (channel_cfg->gain != ADC_GAIN_1) {
		LOG_ERR("Invalid channel gain");
		err = -EINVAL;
		goto release;
	}

	if (channel_cfg->reference != ADC_REF_INTERNAL) {
		LOG_ERR("Invalid channel reference");
		err = -EINVAL;
		goto release;
	}

	if (adc_stm32_sampling_time_setup(dev, channel_cfg->channel_id,
					  channel_cfg->acquisition_time) != 0) {
		LOG_ERR("Invalid sampling time");
		err = -EINVAL;
		goto release;
	}

#if ADC_STM32_DT_ANY_INST_HAS_CHANNEL_PRESELECTION && defined(CONFIG_ADC_STM32_INJECTED_CHANNELS)
	err = adc_stm32_preselection_setup(dev, channel_cfg->channel_id);
	if (err < 0) {
		LOG_ERR("Error setting preselection register");
		goto release;
	}
#endif /* ADC_STM32_DT_ANY_INST_HAS_CHANNEL_PRESELECTION && CONFIG_ADC_STM32_INJECTED_CHANNELS */

	err = adc_stm32_assign_internal_channel(dev, channel_cfg->channel_id,
						channel_cfg->input_positive);
	if (err < 0) {
		LOG_ERR("Error setting internal channel");
		goto release;
	}

#ifdef CONFIG_SOC_SERIES_STM32H5X
	if (channel_cfg->channel_id == 0) {
		/* To read channel 0 of either ADC on H5, Option bit 0 of ADC1 must be set. */
		LL_ADC_EnableChannel0_GPIO(ADC1);
	}
#endif

	LOG_DBG("Channel setup succeeded!");

release:
	adc_context_release(&data->ctx, err);

	return err;
}

#if defined(CONFIG_SOC_SERIES_STM32C0X) ||							\
	defined(CONFIG_SOC_SERIES_STM32G0X) ||							\
	defined(CONFIG_SOC_SERIES_STM32L0X) ||							\
	defined(CONFIG_SOC_SERIES_STM32U0X) ||							\
	(defined(CONFIG_SOC_SERIES_STM32WBX) && defined(ADC_SUPPORT_2_5_MSPS)) ||		\
	defined(CONFIG_SOC_SERIES_STM32WLX)
#define ADC_STM32_HAS_INDIVIDUAL_CLOCK_MODE
#endif

#if defined(CONFIG_SOC_SERIES_STM32H7X) || defined(ADC_STM32_HAS_INDIVIDUAL_CLOCK_MODE)
static bool adc_stm32_is_clk_sync(const struct adc_stm32_cfg *config)
{
	if (config->clk_prescaler == LL_ADC_CLOCK_SYNC_PCLK_DIV1 ||
	    config->clk_prescaler == LL_ADC_CLOCK_SYNC_PCLK_DIV2 ||
	    config->clk_prescaler == LL_ADC_CLOCK_SYNC_PCLK_DIV4) {
		return true;
	}

	return false;
}
#endif

#if defined(CONFIG_SOC_SERIES_STM32H7X)
static inline int adc_stm32_get_input_freq_prescaler(void)
{
	int presc = 2;

#ifdef STM32H74X_ADC
	/* For revision Y we have no prescaler of 2 */
	if (LL_DBGMCU_GetRevisionID() <= 0x1003) {
		presc = 1;
	}
#endif

	return presc;
}

static int adc_stm32_get_clock_prescaler(const struct adc_stm32_cfg *config)
{
	switch (config->clk_prescaler) {
	case LL_ADC_CLOCK_SYNC_PCLK_DIV1:
	case LL_ADC_CLOCK_ASYNC_DIV1:
		return 1;
	case LL_ADC_CLOCK_SYNC_PCLK_DIV2:
	case LL_ADC_CLOCK_ASYNC_DIV2:
		return 2;
	case LL_ADC_CLOCK_SYNC_PCLK_DIV4:
	case LL_ADC_CLOCK_ASYNC_DIV4:
		return 4;
	case LL_ADC_CLOCK_ASYNC_DIV6:
		return 6;
	case LL_ADC_CLOCK_ASYNC_DIV8:
		return 8;
	case LL_ADC_CLOCK_ASYNC_DIV10:
		return 10;
	case LL_ADC_CLOCK_ASYNC_DIV12:
		return 12;
	case LL_ADC_CLOCK_ASYNC_DIV16:
		return 16;
	case LL_ADC_CLOCK_ASYNC_DIV32:
		return 32;
	case LL_ADC_CLOCK_ASYNC_DIV64:
		return 64;
	case LL_ADC_CLOCK_ASYNC_DIV128:
		return 128;
	case LL_ADC_CLOCK_ASYNC_DIV256:
		return 256;
	default:
		return -EINVAL;
	}
}

static int adc_stm32h7_setup_boost(const struct device *dev)
{
	const struct adc_sub_stm32_cfg *config = dev->config;
	const struct adc_stm32_cfg *parent_config = adc_stm32_get_parent_cfg(config);
	const struct adc_stm32_clk_cfg *clk_cfg = parent_config->clk_cfg;
	const struct device *const clk = DEVICE_DT_GET(STM32_CLOCK_CONTROL_NODE);
	ADC_TypeDef *adc = config->base;
	clock_control_subsys_t clk_src;
	uint32_t input_freq;
	uint32_t boost;
	int presc;

	/* Get the input frequency */
	clk_src = (clock_control_subsys_t)(adc_stm32_is_clk_sync(parent_config) ?
					   &clk_cfg->pclken : &clk_cfg->pclken_ker);

	if (clock_control_get_rate(clk, clk_src, &input_freq) != 0) {
		LOG_ERR("Failed to get ADC clock frequency");
		return -EIO;
	}

	/* Adjust the pre-scaler value so that we can divide down the clock */
	presc = adc_stm32_get_clock_prescaler(parent_config);
	if (presc < 0) {
		LOG_ERR("Invalid clock prescaler value");
		return presc;
	}

	input_freq /= presc * adc_stm32_get_input_freq_prescaler();

	if (input_freq <= KHZ(6250)) {
		boost = LL_ADC_BOOST_MODE_6MHZ25;
	} else if (input_freq <= KHZ(12500)) {
		boost = LL_ADC_BOOST_MODE_12MHZ5;
	} else if (input_freq <= MHZ(20)) {
		boost = LL_ADC_BOOST_MODE_20MHZ;
	} else if (input_freq <= MHZ(25)) {
		boost = LL_ADC_BOOST_MODE_25MHZ;
	} else if (input_freq <= MHZ(50)) {
		boost = LL_ADC_BOOST_MODE_50MHZ;
	} else {
		LOG_WRN("ADC clock frequency too high %u", input_freq);
		return -ERANGE;
	}

	LL_ADC_SetBoostMode(adc, boost);

	return 0;
}
#endif

static int adc_stm32_set_clock(const struct adc_stm32_clk_cfg *clk_cfg)
{
	const struct device *const clk = DEVICE_DT_GET(STM32_CLOCK_CONTROL_NODE);

	/* Enable ADC clock source if applicable */
	if (clk_cfg->has_pclken_ker &&
	    clock_control_configure(clk, (clock_control_subsys_t)&clk_cfg->pclken_ker, NULL) != 0) {
		return -EIO;
	}

	/* Configure ADC prescaler (at RCC level) if applicable */
	if (clk_cfg->has_pclken_pre &&
	    clock_control_configure(clk, (clock_control_subsys_t)&clk_cfg->pclken_pre, NULL) != 0) {
		return -EIO;
	}

	if (clock_control_on(clk, (clock_control_subsys_t)&clk_cfg->pclken) != 0) {
		return -EIO;
	}

	return 0;
}

static void adc_stm32_enable_analog_supply(void)
{
#if defined(CONFIG_SOC_SERIES_STM32N6X)
	LL_PWR_EnableVddADC();
#elif defined(CONFIG_SOC_SERIES_STM32U5X) || defined(CONFIG_SOC_SERIES_STM32U3X)
	LL_PWR_EnableVDDA();
#endif /* CONFIG_SOC_SERIES_STM32U5X */
}

#ifdef CONFIG_PM_DEVICE
static void adc_stm32_disable_analog_supply(void)
{
#if defined(CONFIG_SOC_SERIES_STM32N6X)
	LL_PWR_DisableVddADC();
#elif defined(CONFIG_SOC_SERIES_STM32U5X) || defined(CONFIG_SOC_SERIES_STM32U3X)
	LL_PWR_DisableVDDA();
#endif /* CONFIG_SOC_SERIES_STM32U5X */
}
#endif

static int adc_sub_stm32_init_internal(const struct device *dev, bool wakeup)
{
	struct adc_sub_stm32_data *data = dev->data;
	const struct adc_sub_stm32_cfg *config = dev->config;
	__maybe_unused const struct adc_stm32_cfg *parent_config = adc_stm32_get_parent_cfg(config);
	__maybe_unused ADC_TypeDef *adc = config->base;
	int err;

	LOG_DBG("Initializing %s", dev->name);

	data->dev = dev;

	/*
	 * For series that use common channels for sampling time, all
	 * conversion time for all channels on one ADC instance has to
	 * be the same.
	 * For series that use two common channels, there can be up to two
	 * conversion times selected for all channels in a sequence.
	 * This additional table is for checking that the conversion time
	 * selection of all channels respects these requirements.
	 */
	data->acq_time_index[0] = -1;
	data->acq_time_index[1] = -1;

#if DT_HAS_COMPAT_STATUS_OKAY(st_stm32f1_adc) || DT_HAS_COMPAT_STATUS_OKAY(st_stm32f4_adc)
	adc_stm32_set_clock(config->clk_cfg);
#endif /* DT_HAS_COMPAT_STATUS_OKAY(st_stm32f1_adc) || DT_HAS_COMPAT_STATUS_OKAY(st_stm32f4_adc) */

#if DT_ANY_INST_HAS_PROP_STATUS_OKAY(st_adc_clock_source)
#if defined(CONFIG_SOC_SERIES_STM32F0X)
	LL_ADC_SetClock(adc, parent_config->clk_prescaler);
#elif DT_HAS_COMPAT_STATUS_OKAY(st_stm32f4_adc)
	/* Set prescaler for STM32F4 series here instead of in parent init because
	 * when the parent init is called, none of the ADCs is enabled yet, so the common registers
	 * are not clocked and the prescaler cannot be set.
	 */
	LL_ADC_SetCommonClock(parent_config->base, parent_config->clk_prescaler);
#elif defined(ADC_STM32_HAS_INDIVIDUAL_CLOCK_MODE)
	if (adc_stm32_is_clk_sync(parent_config)) {
		LL_ADC_SetClock(adc, parent_config->clk_prescaler);
	} else {
		LL_ADC_SetClock(adc, LL_ADC_CLOCK_ASYNC);
	}
#endif
#endif /* DT_ANY_INST_HAS_PROP_STATUS_OKAY(st_adc_clock_source) */

#ifdef CONFIG_SOC_SERIES_STM32H7X
	/* Set boost according to input frequency */
	err = adc_stm32h7_setup_boost(dev);
#endif /* CONFIG_SOC_SERIES_STM32H7X */

	/* Configure ADC inputs as specified in Device Tree, if any */
	err = pinctrl_apply_state(config->pcfg, PINCTRL_STATE_DEFAULT);
	if ((err < 0) && (err != -ENOENT)) {
		/*
		 * If the ADC is used only with internal channels, then no pinctrl is
		 * provided in Device Tree, and pinctrl_apply_state returns -ENOENT,
		 * but this should not be treated as an error.
		 */
		LOG_ERR("ADC pinctrl setup failed (%d)", err);
		return err;
	}

	adc_stm32_enable_analog_supply();

#ifdef CONFIG_ADC_STM32_DMA
	if ((data->dma.dma_dev != NULL) &&
	    !device_is_ready(data->dma.dma_dev)) {
		LOG_ERR("%s device not ready", data->dma.dma_dev->name);
		return -ENODEV;
	}
#endif /* CONFIG_ADC_STM32_DMA */

#if ADC_STM32_DT_ANY_INST_HAS_DEEP_POWERDOWN
	if (parent_config->has_deep_powerdown) {
		LL_ADC_DisableDeepPowerDown(adc);
	}
#endif /* ADC_STM32_DT_ANY_INST_HAS_DEEP_POWERDOWN */

#if ADC_STM32_DT_ANY_INST_HAS_INTERNAL_REGULATOR_TYPE(INTERNAL_REGULATOR_STARTUP_SW_DELAY) || \
	ADC_STM32_DT_ANY_INST_HAS_INTERNAL_REGULATOR_TYPE(INTERNAL_REGULATOR_STARTUP_HW_STATUS)
	/*
	 * Many ADC modules need some time to be stabilized before performing
	 * any enable or calibration actions.
	 */
	if (parent_config->internal_regulator != INTERNAL_REGULATOR_NONE) {
		LL_ADC_EnableInternalRegulator(adc);
	}

	/* Wait for Internal regulator stabilisation
	 * Some series have a dedicated status bit, others rely on a delay
	 */
#if ADC_STM32_DT_ANY_INST_HAS_INTERNAL_REGULATOR_TYPE(INTERNAL_REGULATOR_STARTUP_SW_DELAY)
	if (parent_config->internal_regulator == INTERNAL_REGULATOR_STARTUP_SW_DELAY) {
		k_busy_wait(LL_ADC_DELAY_INTERNAL_REGUL_STAB_US);
	}
#endif /* ADC_STM32_DT_ANY_INST_HAS_INTERNAL_REGULATOR_TYPE(INTERNAL_REGULATOR_STARTUP_SW_DELAY) */
#if ADC_STM32_DT_ANY_INST_HAS_INTERNAL_REGULATOR_TYPE(INTERNAL_REGULATOR_STARTUP_HW_STATUS)
	if (parent_config->internal_regulator == INTERNAL_REGULATOR_STARTUP_HW_STATUS) {
		while (LL_ADC_IsActiveFlag_LDORDY(adc) == 0) {
		}
	}
#endif /* ADC_STM32_DT_ANY_INST_HAS_INTERNAL_REGULATOR_TYPE(INTERNAL_REGULATOR_STARTUP_HW_STATUS) */

#endif /* INTERNAL_REGULATOR_STARTUP_SW_DELAY || INTERNAL_REGULATOR_STARTUP_HW_STATUS */

	if (config->irq_cfg_func) {
		config->irq_cfg_func();
	}

#if defined(HAS_CALIBRATION)
	adc_stm32_calibrate(dev, true);
	LL_ADC_REG_SetTriggerSource(adc, LL_ADC_REG_TRIG_SOFTWARE);
#endif /* HAS_CALIBRATION */

#ifdef CONFIG_ADC_STM32_VREFINT_CALIBRATE
	if (adc_stm32_is_vrefint_owner(dev) && !wakeup) {
		int merr = adc_stm32_vrefint_measure(dev);

		if (merr != 0) {
			LOG_WRN("VREFINT measure failed (%d); using DT vref-mv", merr);
		}
	}
#endif /* CONFIG_ADC_STM32_VREFINT_CALIBRATE */

	/* If several ADCs are used and share a common clock property (for example ADC1/2 prescaler
	 * value on STM32U5), none of them should be enabled when the clock is set.
	 * To that end, make sure to disable ADC at the end of the initialization, it will be
	 * enabled later when necessary anyway.
	 */
	adc_stm32_disable(adc, true);

	adc_context_unlock_unconditionally(&data->ctx);

#ifdef CONFIG_ADC_STM32_INJECTED_CHANNELS
	LL_ADC_INJ_SetTriggerSource(adc, LL_ADC_INJ_TRIG_SOFTWARE);
	adc_context_unlock_unconditionally(&data->inj_ctx);
#endif /* CONFIG_ADC_STM32_INJECTED_CHANNELS */

	return 0;
}

static int adc_sub_stm32_init(const struct device *dev)
{
	return adc_sub_stm32_init_internal(dev, false);
}

static inline int adc_sub_stm32_resume(const struct device *dev)
{
	return adc_sub_stm32_init_internal(dev, true);
}

static int adc_stm32_init(const struct device *dev)
{
	__maybe_unused const struct adc_stm32_cfg *config = dev->config;
	int err = 0;

#if !DT_HAS_COMPAT_STATUS_OKAY(st_stm32f1_adc) && !DT_HAS_COMPAT_STATUS_OKAY(st_stm32f4_adc)
	err = adc_stm32_set_clock(config->clk_cfg);

#if DT_ANY_INST_HAS_PROP_STATUS_OKAY(st_adc_clock_source) && !defined(CONFIG_SOC_SERIES_STM32F0X)
	ADC_Common_TypeDef *adcc = config->base;

#if defined(ADC_STM32_HAS_INDIVIDUAL_CLOCK_MODE)
	if (!adc_stm32_is_clk_sync(config)) {
		LL_ADC_SetCommonClock(adcc, config->clk_prescaler);
	}
#else
	LL_ADC_SetCommonClock(adcc, config->clk_prescaler);

#endif
#endif /* DT_ANY_INST_HAS_PROP_STATUS_OKAY(st_adc_clock_source) && !defined(STM32F0X) */

#endif /* !DT_HAS_COMPAT_STATUS_OKAY(st_stm32f1_adc)&&!DT_HAS_COMPAT_STATUS_OKAY(st_stm32f4_adc) */

	return err;
}

#ifdef CONFIG_PM_DEVICE
static int adc_stm32_suspend_setup(const struct device *dev)
{
	const struct adc_sub_stm32_cfg *config = dev->config;
	__maybe_unused const struct adc_stm32_cfg *parent_config = adc_stm32_get_parent_cfg(config);
	ADC_TypeDef *adc = config->base;
	const struct device *const clk = DEVICE_DT_GET(STM32_CLOCK_CONTROL_NODE);
	const struct adc_stm32_clk_cfg *clk_cfg = adc_stm32_get_clk_cfg(config);
	int err;

	/* Disable ADC */
	adc_stm32_disable(adc, true);

#if ADC_STM32_DT_ANY_INST_HAS_INTERNAL_REGULATOR_TYPE(INTERNAL_REGULATOR_STARTUP_SW_DELAY) || \
	ADC_STM32_DT_ANY_INST_HAS_INTERNAL_REGULATOR_TYPE(INTERNAL_REGULATOR_STARTUP_HW_STATUS)
	if (parent_config->internal_regulator != INTERNAL_REGULATOR_NONE) {
		LL_ADC_DisableInternalRegulator(adc);
	}
#endif /* INTERNAL_REGULATOR_STARTUP_SW_DELAY || INTERNAL_REGULATOR_STARTUP_HW_STATUS */

#if ADC_STM32_DT_ANY_INST_HAS_DEEP_POWERDOWN
	if (parent_config->has_deep_powerdown) {
		LL_ADC_EnableDeepPowerDown(adc);
	}
#endif

	adc_stm32_disable_analog_supply();

	/* Stop device clock. Note: fixed clocks are not handled yet. */
	err = clock_control_off(clk, (clock_control_subsys_t)&clk_cfg->pclken);
	if (err != 0) {
		LOG_ERR("Could not disable ADC clock");
		return err;
	}

	/* Move pins to sleep state */
	err = pinctrl_apply_state(config->pcfg, PINCTRL_STATE_SLEEP);
	if ((err < 0) && (err != -ENOENT)) {
		/*
		 * If returning -ENOENT, no pins where defined for sleep mode :
		 * Do not output on console (might sleep already) when going to sleep,
		 * "ADC pinctrl sleep state not available"
		 * and don't block PM suspend.
		 * Else return the error.
		 */
		return err;
	}

	return 0;
}

static int adc_stm32_pm_action(const struct device *dev,
			       enum pm_device_action action)
{
	const struct adc_sub_stm32_cfg *config = dev->config;
	int err;

	switch (action) {
	case PM_DEVICE_ACTION_RESUME:
		err = adc_stm32_init(config->parent);
		if (err != 0) {
			return err;
		}

		return adc_sub_stm32_resume(dev);
	case PM_DEVICE_ACTION_SUSPEND:
		return adc_stm32_suspend_setup(dev);
	default:
		return -ENOTSUP;
	}

	return 0;
}
#endif /* CONFIG_PM_DEVICE */

#ifdef CONFIG_ADC_STREAM
static void adc_stm32_submit_stream(const struct device *dev, struct rtio_iodev_sqe *iodev_sqe)
{
	struct adc_sub_stm32_data *data = dev->data;
	const struct adc_read_config *read_cfg = iodev_sqe->sqe.iodev->data;
	int rc;

	data->sqe = iodev_sqe;

	adc_context_lock(&data->ctx, false, NULL);
	rc = start_read(dev, read_cfg->sequence);
	adc_context_release(&data->ctx, rc);

	if (rc < 0) {
		LOG_ERR("Error starting conversion (%d)", rc);
	}
}

static int adc_stm32_decoder_get_frame_count(const uint8_t *buffer, uint32_t channel,
					     uint16_t *frame_count)
{
	ARG_UNUSED(buffer);
	ARG_UNUSED(channel);

	*frame_count = 1U;

	return 0;
}

static int adc_stm32_convert_q31(q31_t *out, const uint8_t *buff,
				 uint16_t resolution, uint16_t vref_mv, uint8_t adc_shift)
{
	int32_t data_in = 0;
	uint32_t scale = BIT(resolution);

	uint32_t sensitivity = (vref_mv * (scale - 1)) / scale * 1000 / scale; /* uV / LSB */

	data_in = sys_get_le16(buff);

	*out =  BIT(31 - adc_shift) * sensitivity / 1000000 * data_in;
	return 0;
}

static int adc_stm32_decoder_decode(const uint8_t *buffer, uint32_t channel, uint32_t *fit,
				    uint16_t max_count, void *data_out)
{
	const struct adc_stm32_rtio_data *enc_data = (const struct adc_stm32_rtio_data *)buffer;

	if (*fit != 0U) {
		return 0;
	}

	if (channel >= enc_data->channel_count) {
		return -EINVAL;
	}

	struct adc_data *data = (struct adc_data *)data_out;

	memset(data, 0, sizeof(struct adc_data));
	data->header.base_timestamp_ns = enc_data->timestamp;
	data->header.reading_count = 1;

	data->shift = find_msb_set(enc_data->vref_mv) - 1;

	buffer += sizeof(struct adc_stm32_rtio_data) + channel * sizeof(adc_data_size_t);

	adc_stm32_convert_q31(&data->readings[0].value, buffer,
			      enc_data->res, enc_data->vref_mv, data->shift);

	*fit = 1U;

	return 0;

}

ADC_DECODER_API_DT_DEFINE() = {
	.get_frame_count = adc_stm32_decoder_get_frame_count,
	.decode = adc_stm32_decoder_decode,
};

static int adc_stm32_get_decoder(const struct device *dev, const struct adc_decoder_api **api)
{
	ARG_UNUSED(dev);
	*api = &ADC_DECODER_NAME();

	return 0;
}
#endif

/* Macros for ADC clock source and prescaler */
#if DT_ANY_INST_HAS_PROP_STATUS_OKAY(st_adc_clock_source)

#if defined(CONFIG_SOC_SERIES_STM32F0X)
/* LL_ADC_CLOCK_ASYNC_DIV1 doesn't exist in F0 LL. Define it here. */
#define LL_ADC_CLOCK_ASYNC_DIV1 LL_ADC_CLOCK_ASYNC
#endif

/* st_prescaler property requires 2 elements : clock ASYNC/SYNC and DIV */
#define ADC_STM32_DT_INST_CLOCK(inst)	DT_INST_STRING_UPPER_TOKEN(inst, st_adc_clock_source)
#define ADC_STM32_DT_INST_DIV(inst)	DT_INST_PROP(inst, st_adc_prescaler)

/* Macro to set the prefix depending on the 1st element: check if it is SYNC or ASYNC */
#define ADC_STM32_DT_INST_CLOCK_PREFIX(inst)							\
	COND_CODE_1(IS_EQ(ADC_STM32_DT_INST_CLOCK(inst), SYNC),					\
		(LL_ADC_CLOCK_SYNC_PCLK_DIV),							\
		(LL_ADC_CLOCK_ASYNC_DIV))

/* Concat prefix (1st element) and DIV value (2nd element) of st,adc-prescaler */
#define ADC_STM32_DT_INST_PRESC(inst)								\
	CONCAT(ADC_STM32_DT_INST_CLOCK_PREFIX(inst), ADC_STM32_DT_INST_DIV(inst))

/* Some series (for example STM32L1) define adc_ker clocks on child ADC nodes. */
#define ADC_SUB_STM32_DT_HAS_ADC_KER(node_id) DT_CLOCKS_HAS_NAME(node_id, adc_ker) ||
#define ADC_STM32_DT_INST_ANY_CHILD_HAS_ADC_KER(inst) \
	(DT_INST_FOREACH_CHILD_STATUS_OKAY(inst, ADC_SUB_STM32_DT_HAS_ADC_KER) 0)

/* Macro to check if the ADC instance clock setup is correct */
#define ADC_STM32_DT_INST_CHECK_CLOCK(inst)							\
	BUILD_ASSERT(IS_EQ(ADC_STM32_DT_INST_CLOCK(inst), SYNC) ||				\
		DT_INST_CLOCKS_HAS_NAME(inst, adc_ker) ||					\
		ADC_STM32_DT_INST_ANY_CHILD_HAS_ADC_KER(inst),					\
		"ASYNC clock mode defined without ASYNC clock defined in parent or active child")

#else /* DT_ANY_INST_HAS_PROP_STATUS_OKAY(st_adc_clock_source) */

#define ADC_STM32_DT_INST_PRESC(inst)	0
#define ADC_STM32_DT_INST_CHECK_CLOCK(inst)

#endif /* !DT_ANY_INST_HAS_PROP_STATUS_OKAY(st_adc_clock_source) */


#if defined(CONFIG_ADC_STM32_DMA)

#define ADC_SUB_STM32_DT_DMA_CHANNEL_INIT(node_id, src_dev, dest_dev)			\
	.dma = {									\
		.dma_dev = DEVICE_DT_GET(DT_DMAS_CTLR_BY_IDX(node_id, 0)),		\
		.channel = DT_DMAS_CELL_BY_IDX(node_id, 0, channel),			\
		.dma_cfg = {								\
			.dma_slot = STM32_DT_DMA_SLOT_BY_IDX(node_id, 0),		\
			.channel_direction = STM32_DMA_CONFIG_DIRECTION(		\
				STM32_DT_DMA_CHANNEL_CONFIG_BY_IDX(node_id, 0)),	\
			.source_data_size = STM32_DMA_CONFIG_##src_dev##_DATA_SIZE(	\
				STM32_DT_DMA_CHANNEL_CONFIG_BY_IDX(node_id, 0)),	\
			.dest_data_size = STM32_DMA_CONFIG_##dest_dev##_DATA_SIZE(	\
				STM32_DT_DMA_CHANNEL_CONFIG_BY_IDX(node_id, 0)),	\
			/* single transfers (burst length = data size) */		\
			.source_burst_length = STM32_DMA_CONFIG_##src_dev##_DATA_SIZE(	\
				STM32_DT_DMA_CHANNEL_CONFIG_BY_IDX(node_id, 0)),	\
			.dest_burst_length = STM32_DMA_CONFIG_##dest_dev##_DATA_SIZE(	\
				STM32_DT_DMA_CHANNEL_CONFIG_BY_IDX(node_id, 0)),	\
			.channel_priority = STM32_DMA_CONFIG_PRIORITY(			\
				STM32_DT_DMA_CHANNEL_CONFIG_BY_IDX(node_id, 0)),	\
			.dma_callback = dma_callback,					\
			.block_count = 2,						\
		},									\
	}

#else /* CONFIG_ADC_STM32_DMA */

#define ADC_SUB_STM32_DT_DMA_CHANNEL_INIT(node_id, src_dev, dest_dev)

#endif /* CONFIG_ADC_STM32_DMA */

#if !defined(CONFIG_ADC_STM32_DMA) || defined(CONFIG_ADC_STM32_INJECTED_CHANNELS)

/*
 * For series that share interrupt lines for multiple ADC instances
 * and have separate interrupt lines for other ADCs (example,
 * STM32G473 has 5 ADC instances, ADC1 and ADC2 share IRQn 18 while
 * ADC3, ADC4 and ADC5 use IRQns 47, 61 and 62 respectively), generate
 * a single common ISR function for each IRQn and call adc_stm32_isr
 * for each device using that interrupt line for all enabled ADCs.
 *
 * To achieve the above, a single owner must be chosen for each IRQn used by
 * ADC children. Ownership is selected using the smallest DT dependency
 * ordinal among ADC child nodes sharing that IRQn.
 *
 * This owner node generates the code for the common ISR and for installing
 * and enabling it while any other ADC sharing the same IRQn skips this
 * code generation and does nothing. The common ISR code is generated
 * to include calls to adc_stm32_isr for all instances using that same
 * IRQn. From the example above, four ISR functions would be generated
 * for IRQn 18, 47, 61 and 62, with possible owner ADC instances
 * being ADC1, ADC3, ADC4 and ADC5 if all ADCs were enabled, with the
 * ISR function 18 calling adc_stm32_isr for both ADC1 and ADC2.
 *
 * For some of the macros below, pseudo-code is provided to describe
 * its function.
 */

/*
 * return (irqn == device_irqn(node_id)) ? dep_ord(node_id) : NULL
 */
#define ADC_SUB_STM32_DT_GET_IRQN_OWNER_INTERNAL(node_id, irqn)					\
	COND_CODE_1(IS_EQ(irqn, DT_IRQN(node_id)), (DT_DEP_ORD(node_id),), (EMPTY,))

/*
 * Returns the owner dependency ordinal for a given IRQn.
 *
 * ords = []
 * for adc_node in all_active_adcs:
 *     ords.append(get_irqn_owner_internal(device_irqn(adc_node)))
 * for ord in ords:
 *     if ord == NULL:
 *         ords.remove(ord)
 * return ords[0]
 */
#define ADC_SUB_STM32_DT_GET_IRQN_OWNER(node_id)						\
	GET_ARG_N(1, LIST_DROP_EMPTY(DT_INST_FOREACH_STATUS_OKAY_VARGS(				\
		DT_INST_FOREACH_CHILD_STATUS_OKAY_VARGS,					\
		ADC_SUB_STM32_DT_GET_IRQN_OWNER_INTERNAL, DT_IRQN(node_id))))

/*
 * Provides code for calling adc_stm32_isr for a child if its IRQn matches:
 *
 * if (irqn == device_irqn(node_id)):
 *     return "adc_stm32_isr(DEVICE_DT_GET(node_id));"
 */
#define ADC_SUB_STM32_DT_HANDLE_IRQS(node_id, irqn)						\
	COND_CODE_1(IS_EQ(irqn, DT_IRQN(node_id)), (adc_stm32_isr(DEVICE_DT_GET(node_id));),	\
		    (EMPTY))

/*
 * Name of the common ISR for a given child node IRQn.
 * Example, for an ADC child with IRQn 18, returns
 * "adc_stm32_isr_18".
 */
#define ADC_SUB_STM32_DT_ISR_FUNC(node_id) CONCAT(adc_stm32_isr_, DT_IRQN(node_id))

/*
 * Macro for generating code for the common ISRs (by looping of all
 * ADC instances that share the same IRQn as that of the given device
 * by index) and the function for setting up the ISR.
 *
 * Both owner and non-owner children participate in HANDLE_IRQS expansion,
 * but only the owner emits ISR function and IRQ setup code.
 */
#define ADC_SUB_STM32_DT_GENERATE_ISR_CODE(node_id)						\
	static void ADC_SUB_STM32_DT_ISR_FUNC(node_id)(void)					\
	{											\
		DT_INST_FOREACH_STATUS_OKAY_VARGS(DT_INST_FOREACH_CHILD_STATUS_OKAY_VARGS,	\
						ADC_SUB_STM32_DT_HANDLE_IRQS, DT_IRQN(node_id))	\
	}											\
												\
	static void CONCAT(ADC_SUB_STM32_DT_ISR_FUNC(node_id), _init)(void)			\
	{											\
		IRQ_CONNECT(DT_IRQN(node_id), DT_IRQ(node_id, priority),			\
			    ADC_SUB_STM32_DT_ISR_FUNC(node_id), NULL, 0);			\
		irq_enable(DT_IRQN(node_id));							\
	}

/*
 * Check if the given node is the owner of its IRQn.
 */
#define ADC_SUB_STM32_DT_IS_IRQ_OWNER(node_id)							\
	IS_EQ(DT_DEP_ORD(node_id), ADC_SUB_STM32_DT_GET_IRQN_OWNER(node_id))

/*
 * Limit generating code to only the owner node:
 *
 * if (dep_ord(node_id) == get_irqn_owner(node_id)):
 *     generate_isr_code(node_id)
 */
#define ADC_SUB_STM32_DT_GENERATE_ISR(node_id)							\
	COND_CODE_1(ADC_SUB_STM32_DT_IS_IRQ_OWNER(node_id),					\
		    (ADC_SUB_STM32_DT_GENERATE_ISR_CODE(node_id)), (EMPTY))

#define ADC_STM32_DT_INST_GENERATE_ISR(inst)							\
	DT_INST_FOREACH_CHILD_STATUS_OKAY(inst, ADC_SUB_STM32_DT_GENERATE_ISR)

DT_INST_FOREACH_STATUS_OKAY(ADC_STM32_DT_INST_GENERATE_ISR)

/* Only owner nodes need to call the ISR setup function */
#define ADC_SUB_STM32_DT_IRQ_FUNC(node_id)							\
	.irq_cfg_func = COND_CODE_1(ADC_SUB_STM32_DT_IS_IRQ_OWNER(node_id),			\
				    (CONCAT(ADC_SUB_STM32_DT_ISR_FUNC(node_id), _init)), (NULL))

#else /* !CONFIG_ADC_STM32_DMA || CONFIG_ADC_STM32_INJECTED_CHANNELS */

#define ADC_SUB_STM32_DT_IRQ_FUNC(node_id)	.irq_cfg_func = NULL

#endif /* !CONFIG_ADC_STM32_DMA || CONFIG_ADC_STM32_INJECTED_CHANNELS */

#define ADC_SUB_STM32_DT_DMA_CHANNEL(node_id, src, dest)					\
	COND_CODE_1(DT_DMAS_HAS_IDX(node_id, 0),						\
			(ADC_SUB_STM32_DT_DMA_CHANNEL_INIT(node_id, src, dest)),		\
			(/* Required for other adc instances without dma */))

#define LIST_RESOLUTION(i, inst)								\
	CONCAT(LL_ADC_RESOLUTION_, DT_INST_PROP_BY_IDX(inst, st_adc_resolutions, i), B)


#if !DT_HAS_COMPAT_STATUS_OKAY(st_stm32f1_adc) && !DT_HAS_COMPAT_STATUS_OKAY(st_stm32f4_adc)
#define ADC_STM32_DT_INST_CLOCK_INIT(inst)							\
	static const struct adc_stm32_clk_cfg clk_cfg##inst = {					\
		.pclken = STM32_DT_INST_CLOCK_INFO_BY_NAME(inst, adcx),				\
		IF_ENABLED(DT_INST_CLOCKS_HAS_NAME(inst, adc_ker),				\
			   (.pclken_ker = STM32_DT_INST_CLOCK_INFO_BY_NAME(inst, adc_ker),	\
			    .has_pclken_ker = true,))						\
		IF_ENABLED(DT_INST_CLOCKS_HAS_NAME(inst, adc_pre),				\
			   (.pclken_pre = STM32_DT_INST_CLOCK_INFO_BY_NAME(inst, adc_pre),	\
			    .has_pclken_pre = true,))						\
	}

#define ADC_SUB_STM32_DT_CLOCK_INIT(node_id)							\
	static const struct adc_stm32_clk_cfg sub_clk_cfg##node_id = {0}
#else
#define ADC_STM32_DT_INST_CLOCK_INIT(inst)							\
	static const struct adc_stm32_clk_cfg clk_cfg##inst = {0}

#define ADC_SUB_STM32_DT_CLOCK_INIT(node_id)							\
	static const struct adc_stm32_clk_cfg sub_clk_cfg##node_id = {				\
		.pclken = STM32_DT_CLOCK_INFO_BY_NAME(node_id, adcx),				\
		IF_ENABLED(DT_CLOCKS_HAS_NAME(node_id, adc_ker),				\
			   (.pclken_ker = STM32_DT_CLOCK_INFO_BY_NAME(node_id, adc_ker),	\
			    .has_pclken_ker = true,))						\
		IF_ENABLED(DT_CLOCKS_HAS_NAME(node_id, adc_pre),				\
			   (.pclken_pre = STM32_DT_CLOCK_INFO_BY_NAME(node_id, adc_pre),	\
			    .has_pclken_pre = true,))						\
	}
#endif

/* clang-format off */
#define ADC_SUB_STM32_DT_INIT(node_id)								\
												\
	PINCTRL_DT_DEFINE(node_id);								\
												\
	ADC_SUB_STM32_DT_CLOCK_INIT(node_id);							\
												\
	static const struct adc_sub_stm32_cfg adc_sub_stm32_cfg_##node_id = {			\
		.base = (ADC_TypeDef *)DT_REG_ADDR(node_id),					\
		.parent = DEVICE_DT_GET(DT_PARENT(node_id)),					\
		ADC_SUB_STM32_DT_IRQ_FUNC(node_id),						\
		.clk_cfg = &sub_clk_cfg##node_id,						\
		.pcfg = PINCTRL_DT_DEV_CONFIG_GET(node_id),					\
		.differential_channels_used =							\
			(ADC_STM32_DT_ANY_NODE_HAS_DIFFERENTIAL(node_id) > 0),			\
		IF_ENABLED(CONFIG_ADC_STM32_VREFINT_CALIBRATE,					\
			   (.has_vrefint = STM32_ADC_HAS_VREFINT(node_id),			\
			    .vrefint_channel = STM32_ADC_VREFINT_CHANNEL(node_id),		\
			    .vrefint_cal_mv = STM32_ADC_VREFINT_CAL_MV(node_id),		\
			    .vrefint_cal_shift = STM32_ADC_VREFINT_CAL_SHIFT(node_id),		\
			    STM32_ADC_VREFINT_CAL_SRC(node_id)))				\
	};											\
												\
	static struct adc_sub_stm32_data adc_stm32_data_##node_id = {				\
		ADC_CONTEXT_INIT_TIMER(adc_stm32_data_##node_id, ctx),				\
		ADC_CONTEXT_INIT_LOCK(adc_stm32_data_##node_id, ctx),				\
		ADC_CONTEXT_INIT_SYNC(adc_stm32_data_##node_id, ctx),				\
		IF_ENABLED(CONFIG_ADC_STM32_INJECTED_CHANNELS,					\
			   (ADC_CONTEXT_INIT_TIMER(adc_stm32_data_##node_id, inj_ctx),		\
			    ADC_CONTEXT_INIT_LOCK(adc_stm32_data_##node_id, inj_ctx),		\
			    ADC_CONTEXT_INIT_SYNC(adc_stm32_data_##node_id, inj_ctx),))		\
		.internal_channel_id = {[0 ... (STM32_NB_INTERNAL_INPUTS - 1)] =		\
			STM32_NO_INTERNAL_CHANNEL},						\
		ADC_SUB_STM32_DT_DMA_CHANNEL(node_id, PERIPHERAL, MEMORY)			\
	};											\
												\
	PM_DEVICE_DT_DEFINE(node_id, adc_stm32_pm_action);					\
												\
	static DEVICE_API(adc, adc_stm32_api_##node_id) = {					\
		.channel_setup = adc_stm32_channel_setup,					\
		.read = adc_stm32_read_sync,							\
		IF_ENABLED(CONFIG_ADC_ASYNC,							\
			   (.read_async = adc_stm32_read_async,))				\
		.ref_internal = DT_PROP(DT_PARENT(node_id), vref_mv),				\
		IF_ENABLED(CONFIG_ADC_STM32_VREFINT_CALIBRATE,					\
			   (.ref_get = adc_stm32_ref_get,))					\
		IF_ENABLED(CONFIG_ADC_STREAM,							\
			   (.submit = adc_stm32_submit_stream,					\
			    .get_decoder = adc_stm32_get_decoder,))				\
	};											\
												\
	DEVICE_DT_DEFINE(node_id, adc_sub_stm32_init,						\
			 PM_DEVICE_DT_GET(node_id),						\
			 &adc_stm32_data_##node_id, &adc_sub_stm32_cfg_##node_id,		\
			 POST_KERNEL, CONFIG_ADC_INIT_PRIORITY,					\
			 &adc_stm32_api_##node_id);

#define ADC_STM32_DT_INST_INIT(inst)								\
												\
	ADC_STM32_DT_INST_CHECK_CLOCK(inst);							\
												\
	ADC_STM32_DT_INST_CLOCK_INIT(inst);							\
												\
	static const uint8_t table_raw_resolution##inst[] =					\
		DT_INST_PROP(inst, st_adc_resolutions);						\
												\
	static const uint32_t table_ll_resolution##inst[] = {					\
		LISTIFY(DT_INST_PROP_LEN(inst, st_adc_resolutions),				\
			LIST_RESOLUTION, (,), inst),						\
	};											\
												\
	static const struct adc_stm32_cfg adc_stm32_cfg_##inst = {				\
		.base = (ADC_Common_TypeDef *)STM32_ADC_COMMON_INSTANCE(			\
			(ADC_TypeDef *)DT_INST_REG_ADDR(inst)),					\
		.clk_cfg = &clk_cfg##inst,							\
		.clk_prescaler = ADC_STM32_DT_INST_PRESC(inst),					\
		.sequencer_type = CONCAT(SEQUENCER_,						\
			DT_INST_STRING_UPPER_TOKEN(inst, st_adc_sequencer)),			\
		.oversampler_type = CONCAT(OVERSAMPLER_,					\
			DT_INST_STRING_UPPER_TOKEN(inst, st_adc_oversampler)),			\
		.internal_regulator = CONCAT(INTERNAL_REGULATOR_,				\
			DT_INST_STRING_UPPER_TOKEN(inst, st_adc_internal_regulator)),		\
		.has_deep_powerdown = DT_INST_PROP(inst, st_adc_has_deep_powerdown),		\
		.has_channel_preselection =							\
			DT_INST_PROP(inst, st_adc_has_channel_preselection),			\
		.has_differential_support =							\
			DT_INST_PROP(inst, st_adc_has_differential_support),			\
		.has_injected_support = DT_INST_PROP(inst, st_adc_has_injected_support),	\
		.sampling_time_table = DT_INST_PROP(inst, sampling_times),			\
		.num_sampling_time_common_channels =						\
			DT_INST_PROP_OR(inst, num_sampling_time_common_channels, 0),		\
		.table_resolution_size = DT_INST_PROP_LEN(inst, st_adc_resolutions),		\
		.table_raw_resolution = table_raw_resolution##inst,				\
		.table_ll_resolution = table_ll_resolution##inst,				\
	};											\
												\
	static struct adc_stm32_data adc_stm32_data_##inst = {					\
	};											\
												\
	DEVICE_DT_INST_DEFINE(inst, &adc_stm32_init, NULL, &adc_stm32_data_##inst,		\
			      &adc_stm32_cfg_##inst, POST_KERNEL, CONFIG_ADC_INIT_PRIORITY,	\
			      NULL);								\
	DT_INST_FOREACH_CHILD_STATUS_OKAY(inst, ADC_SUB_STM32_DT_INIT)

/* clang-format on */
DT_INST_FOREACH_STATUS_OKAY(ADC_STM32_DT_INST_INIT)
