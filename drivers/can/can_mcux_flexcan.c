/*
 * Copyright (c) 2019-2026 Vestas Wind Systems A/S
 * Copyright 2025-2026 NXP
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/* Base driver compatible */
#define DT_DRV_COMPAT nxp_flexcan

/* CAN FD extension compatible */
#define FLEXCAN_FD_DRV_COMPAT nxp_flexcan_fd

#include <zephyr/kernel.h>
#include <zephyr/sys/atomic.h>
#include <zephyr/drivers/can.h>
#include <zephyr/drivers/can/transceiver.h>
#include <zephyr/drivers/clock_control.h>
#include <zephyr/device.h>
#include <zephyr/sys/byteorder.h>
#include <fsl_flexcan.h>
#include <zephyr/logging/log.h>
#include <zephyr/irq.h>
#include <zephyr/drivers/pinctrl.h>

#include "can_mcux_flexcan.h"

LOG_MODULE_REGISTER(can_mcux_flexcan, CONFIG_CAN_LOG_LEVEL);

#if ((defined(FSL_FEATURE_FLEXCAN_HAS_ERRATA_5641) && FSL_FEATURE_FLEXCAN_HAS_ERRATA_5641) || \
	(defined(FSL_FEATURE_FLEXCAN_HAS_ERRATA_5829) && FSL_FEATURE_FLEXCAN_HAS_ERRATA_5829))
/* the first valid MB should be occupied by ERRATA 5461 or 5829. */
#define RX_START_IDX 1
#else
#define RX_START_IDX 0
#endif

/*
 * Convert from RX message buffer index to allocated filter ID and
 * vice versa.
 */
#define RX_MBIDX_TO_ALLOC_IDX(x) (x)

#if defined(CONFIG_CAN_MCUX_FLEXCAN_FD) && \
	(defined(FSL_FEATURE_FLEXCAN_HAS_ENHANCED_RX_FIFO) && \
	 FSL_FEATURE_FLEXCAN_HAS_ENHANCED_RX_FIFO)
#define MCUX_FLEXCAN_ERX_FIFO 1
/* Table words. A pair holds one extended element or two standard ones. */
#define FLEXCAN_ERX_ELEMENTS 32U
#define FLEXCAN_ERX_NO_ALLOC  0xFFU
#define FLEXCAN_ERX_DRAIN_MAX 16U

static int mcux_flexcan_erx_rebuild(const struct device *dev);
#elif defined(CONFIG_CAN_MCUX_FLEXCAN_FD)
static inline int mcux_flexcan_erx_rebuild(const struct device *dev)
{
	ARG_UNUSED(dev);

	return -ENOTSUP;
}

static inline void mcux_flexcan_erx_drain(const struct device *dev)
{
	ARG_UNUSED(dev);
}
#endif /* CONFIG_CAN_MCUX_FLEXCAN_FD */
#define ALLOC_IDX_TO_RXMB_IDX(x) (x)

/*
 * Convert from TX message buffer index to allocated TX ID and vice
 * versa.
 */
#define TX_MBIDX_TO_ALLOC_IDX(x) (x - ((const struct mcux_flexcan_config *)dev->config)->rx_mb)
#define ALLOC_IDX_TO_TXMB_IDX(x) (x + ((const struct mcux_flexcan_config *)dev->config)->rx_mb)

/* Convert from back from FLEXCAN IDs to Zephyr CAN IDs. */
#define FLEXCAN_ID_TO_CAN_ID_STD(id) \
	((uint32_t)((((uint32_t)(id)) & CAN_ID_STD_MASK) >> CAN_ID_STD_SHIFT))
#define FLEXCAN_ID_TO_CAN_ID_EXT(id) \
	((uint32_t)((((uint32_t)(id)) & (CAN_ID_STD_MASK | CAN_ID_EXT_MASK)) \
	>> CAN_ID_EXT_SHIFT))

#define DEV_CFG(_dev) ((const struct mcux_flexcan_config *)(_dev)->config)
#define DEV_DATA(_dev) ((struct mcux_flexcan_data *)(_dev)->data)

struct mcux_flexcan_config {
	const struct can_driver_config common;

	DEVICE_MMIO_NAMED_ROM(flexcan_mmio);

	const struct device *clock_dev;
	clock_control_subsys_t clock_subsys;
	clock_control_subsys_t clock_cfg;
	uint32_t clk_source;
	uint32_t number_of_mb;
	uint32_t rx_mb;
	uint32_t tx_mb;
	uint8_t max_filters;
	uint8_t timing_registers;
#ifdef CONFIG_CAN_MCUX_FLEXCAN_FD
	bool flexcan_fd;
	flexcan_mb_size_t fd_mb_size;
	uint8_t fd_mb_payload_size;
	bool enhanced_rx_fifo;
#endif /* CONFIG_CAN_MCUX_FLEXCAN_FD */
	void (*irq_config_func)(const struct device *dev);
	void (*irq_enable_func)(void);
	void (*irq_disable_func)(void);
	const struct pinctrl_dev_config *pincfg;
};

struct mcux_flexcan_rx_callback {
	flexcan_rx_mb_config_t mb_config;
	union {
		flexcan_frame_t classic;
#ifdef CONFIG_CAN_MCUX_FLEXCAN_FD
		flexcan_fd_frame_t fd;
#endif /* CONFIG_CAN_MCUX_FLEXCAN_FD */
	} frame;
#ifdef CONFIG_CAN_MCUX_FLEXCAN_FD
	struct can_filter filter;
#endif /* CONFIG_CAN_MCUX_FLEXCAN_FD */
	can_rx_callback_t function;
	void *arg;
};

struct mcux_flexcan_tx_callback {
	can_tx_callback_t function;
	void *arg;
};

struct mcux_flexcan_data {
	struct can_driver_data common;

	DEVICE_MMIO_NAMED_RAM(flexcan_mmio);

	const struct device *dev;
	flexcan_handle_t handle;

	enum can_state state;
	struct can_timing timing;

	atomic_t *rx_allocs;
	atomic_t *tx_allocs;
	struct mcux_flexcan_rx_callback *rx_cbs;
	struct mcux_flexcan_tx_callback *tx_cbs;

	struct k_mutex rx_mutex;
	struct k_mutex tx_mutex;
	struct k_sem tx_allocs_sem;

#ifdef CONFIG_CAN_MCUX_FLEXCAN_FD
	struct can_timing timing_data;

#ifdef MCUX_FLEXCAN_ERX_FIFO
	uint32_t erx_table[FLEXCAN_ERX_ELEMENTS];
	/* Element index to filter id, for routing a hit back to its callback. */
	uint8_t erx_elem_alloc[FLEXCAN_ERX_ELEMENTS];
	flexcan_fd_frame_t erx_frame;
#endif /* MCUX_FLEXCAN_ERX_FIFO */
#endif /* CONFIG_CAN_MCUX_FLEXCAN_FD */
};

static inline CAN_Type *get_base(const struct device *dev)
{
	return (CAN_Type *)DEVICE_MMIO_NAMED_GET(dev, flexcan_mmio);
}

static void mcux_flexcan_set_bit_timing_registers(const struct device *dev,
						  const struct can_timing *timing,
						  const struct can_timing *timing_data)
{
	const struct mcux_flexcan_config *config = dev->config;
#ifdef CONFIG_CAN_MCUX_FLEXCAN_FD
	struct mcux_flexcan_data *data = dev->data;
#endif /* CONFIG_CAN_MCUX_FLEXCAN_FD */
	CAN_Type *base = get_base(dev);
	uint32_t reg;

	switch (config->timing_registers) {
	case CAN_FLEXCAN_TIMING_REGISTERS_CTRL1:
		/* CTRL1 register configuration (CAN classic) */
		reg = base->CTRL1;
		reg &= ~(CAN_CTRL1_PRESDIV_MASK | CAN_CTRL1_RJW_MASK |
			 CAN_CTRL1_PSEG1_MASK | CAN_CTRL1_PSEG2_MASK |
			 CAN_CTRL1_PROPSEG_MASK);
		reg |= FIELD_PREP(CAN_CTRL1_PRESDIV_MASK, timing->prescaler - 1U) |
		       FIELD_PREP(CAN_CTRL1_RJW_MASK, timing->sjw - 1U) |
		       FIELD_PREP(CAN_CTRL1_PSEG1_MASK, timing->phase_seg1 - 1U) |
		       FIELD_PREP(CAN_CTRL1_PSEG2_MASK, timing->phase_seg2 - 1U) |
		       FIELD_PREP(CAN_CTRL1_PROPSEG_MASK, timing->prop_seg - 1U);
		base->CTRL1 = reg;
		break;

#ifdef CAN_CBT_EPSEG1_MASK
	case CAN_FLEXCAN_TIMING_REGISTERS_CBT:
		/* Enable extended bit timing */
		base->CBT |= CAN_CBT_BTF_MASK;

		/* CBT register configuration (arbitration phase) */
		reg = base->CBT;
		reg &= ~(CAN_CBT_EPRESDIV_MASK | CAN_CBT_ERJW_MASK |
			 CAN_CBT_EPSEG1_MASK | CAN_CBT_EPSEG2_MASK |
			 CAN_CBT_EPROPSEG_MASK);
		reg |= FIELD_PREP(CAN_CBT_EPRESDIV_MASK, timing->prescaler - 1U) |
		       FIELD_PREP(CAN_CBT_ERJW_MASK, timing->sjw - 1U) |
		       FIELD_PREP(CAN_CBT_EPSEG1_MASK, timing->phase_seg1 - 1U) |
		       FIELD_PREP(CAN_CBT_EPSEG2_MASK, timing->phase_seg2 - 1U) |
		       FIELD_PREP(CAN_CBT_EPROPSEG_MASK, timing->prop_seg - 1U);
		base->CBT = reg;

#ifdef CONFIG_CAN_MCUX_FLEXCAN_FD
		if (timing_data != NULL) {
			/* FDCBT register configuration (data phase) */
			reg = FIELD_PREP(CAN_FDCBT_FPRESDIV_MASK, timing_data->prescaler - 1U) |
			      FIELD_PREP(CAN_FDCBT_FRJW_MASK, timing_data->sjw - 1U) |
			      FIELD_PREP(CAN_FDCBT_FPSEG1_MASK, timing_data->phase_seg1 - 1U) |
			      FIELD_PREP(CAN_FDCBT_FPSEG2_MASK, timing_data->phase_seg2 - 1U) |
			      FIELD_PREP(CAN_FDCBT_FPROPSEG_MASK, timing_data->prop_seg);
			base->FDCBT = reg;

			/* Configure TDC (Transmitter Delay Compensation) for CAN FD */
			reg = base->FDCTRL;
			reg &= ~(CAN_FDCTRL_TDCOFF_MASK);
			reg |= FIELD_PREP(CAN_FDCTRL_TDCOFF_MASK,
					  CAN_CALC_TDCO((&data->timing_data), 1U, 31U));
			base->FDCTRL = reg;
		}
#endif /* CONFIG_CAN_MCUX_FLEXCAN_FD */
		break;
#endif /* CAN_CBT_EPSEG1_MASK */

#ifdef CAN_ENCBT_NTSEG1_MASK
	case CAN_FLEXCAN_TIMING_REGISTERS_ENCBT:
		/* Enable extended bit timing registers */
		base->CTRL2 |= CAN_CTRL2_BTE_MASK;

		/* EPRS register configuration (prescaler for enhanced arbitration phase) */
		reg = base->EPRS;
		reg &= ~(CAN_EPRS_ENPRESDIV_MASK);
		reg |= FIELD_PREP(CAN_EPRS_ENPRESDIV_MASK, timing->prescaler - 1U);
		base->EPRS = reg;

		/*
		 * ENCBT register configuration (enhanced arbitration phase)
		 * Note: ENCBT does not have PROPSEG, prop_seg should be 0
		 */
		reg = FIELD_PREP(CAN_ENCBT_NRJW_MASK, timing->sjw - 1U) |
		      FIELD_PREP(CAN_ENCBT_NTSEG1_MASK, timing->phase_seg1 - 1U) |
		      FIELD_PREP(CAN_ENCBT_NTSEG2_MASK, timing->phase_seg2 - 1U);
		base->ENCBT = reg;

#ifdef CONFIG_CAN_MCUX_FLEXCAN_FD
		if (timing_data != NULL) {
			/* EPRS register configuration (prescaler for enhanced data phase) */
			reg = base->EPRS;
			reg &= ~(CAN_EPRS_EDPRESDIV_MASK);
			reg |= FIELD_PREP(CAN_EPRS_EDPRESDIV_MASK, timing_data->prescaler - 1U);
			base->EPRS = reg;

			/*
			 * EDCBT register configuration (enhanced data phase)
			 * Note: EDCBT does not have PROPSEG, prop_seg should be 0
			 */
			reg = FIELD_PREP(CAN_EDCBT_DRJW_MASK, timing_data->sjw - 1U) |
			      FIELD_PREP(CAN_EDCBT_DTSEG1_MASK, timing_data->phase_seg1 - 1U) |
			      FIELD_PREP(CAN_EDCBT_DTSEG2_MASK, timing_data->phase_seg2 - 1U);
			base->EDCBT = reg;

			/* Configure TDC (Transmitter Delay Compensation) for CAN FD */
			reg = base->ETDC;
			reg &= ~(CAN_ETDC_ETDCOFF_MASK | CAN_ETDC_TDMDIS_MASK);
			reg |= FIELD_PREP(CAN_ETDC_ETDCOFF_MASK,
					  CAN_CALC_TDCO((&data->timing_data), 1U, 127U));
			base->ETDC = reg;
		}
#endif /* CONFIG_CAN_MCUX_FLEXCAN_FD */
		break;
#endif /* CAN_ENCBT_NTSEG1_MASK */

	default:
		LOG_ERR("Unknown timing-registers value: %d", config->timing_registers);
		break;
	}
}

static int mcux_flexcan_get_core_clock(const struct device *dev, uint32_t *rate)
{
	const struct mcux_flexcan_config *config = dev->config;

	return clock_control_get_rate(config->clock_dev, config->clock_subsys, rate);
}

static int mcux_flexcan_get_max_filters(const struct device *dev, bool ide)
{
	const struct mcux_flexcan_config *config = dev->config;

	ARG_UNUSED(ide);

	return config->max_filters;
}

static int mcux_flexcan_set_timing(const struct device *dev,
				   const struct can_timing *timing)
{
	struct mcux_flexcan_data *data = dev->data;

	if (!timing) {
		return -EINVAL;
	}

	if (data->common.started) {
		return -EBUSY;
	}

	data->timing = *timing;

	return 0;
}

#ifdef CONFIG_CAN_MCUX_FLEXCAN_FD
static int mcux_flexcan_set_timing_data(const struct device *dev,
					const struct can_timing *timing_data)
{
	struct mcux_flexcan_data *data = dev->data;

	if (!timing_data) {
		return -EINVAL;
	}

	if (data->common.started) {
		return -EBUSY;
	}

	data->timing_data = *timing_data;

	return 0;
}
#endif /* CONFIG_CAN_MCUX_FLEXCAN_FD */

static int mcux_flexcan_get_capabilities(const struct device *dev, can_mode_t *cap)
{
	__maybe_unused const struct mcux_flexcan_config *config = dev->config;

	*cap = CAN_MODE_NORMAL | CAN_MODE_LOOPBACK | CAN_MODE_LISTENONLY | CAN_MODE_3_SAMPLES;

	if (IS_ENABLED(CONFIG_CAN_MANUAL_RECOVERY_MODE)) {
		*cap |= CAN_MODE_MANUAL_RECOVERY;
	}

	if (UTIL_AND(IS_ENABLED(CONFIG_CAN_MCUX_FLEXCAN_FD), config->flexcan_fd)) {
		*cap |= CAN_MODE_FD;
	}

	return 0;
}

static status_t mcux_flexcan_mb_start(const struct device *dev, int alloc)
{
	__maybe_unused const struct mcux_flexcan_config *config = dev->config;
	struct mcux_flexcan_data *data = dev->data;
	CAN_Type *base = get_base(dev);
	flexcan_mb_transfer_t xfer;
	status_t status;

	__ASSERT_NO_MSG(alloc >= 0 && alloc < config->rx_mb);

	xfer.mbIdx = ALLOC_IDX_TO_RXMB_IDX(alloc);

#ifdef CONFIG_CAN_MCUX_FLEXCAN_FD
	if ((data->common.mode & CAN_MODE_FD) != 0U) {
		xfer.framefd = &data->rx_cbs[alloc].frame.fd;
		FLEXCAN_SetFDRxMbConfig(base, ALLOC_IDX_TO_RXMB_IDX(alloc),
					&data->rx_cbs[alloc].mb_config, true);
		status = FLEXCAN_TransferFDReceiveNonBlocking(base, &data->handle, &xfer);
	} else {
#endif /* CONFIG_CAN_MCUX_FLEXCAN_FD */
		xfer.frame = &data->rx_cbs[alloc].frame.classic;
		FLEXCAN_SetRxMbConfig(base, ALLOC_IDX_TO_RXMB_IDX(alloc),
				      &data->rx_cbs[alloc].mb_config, true);
		status = FLEXCAN_TransferReceiveNonBlocking(base, &data->handle, &xfer);
#ifdef CONFIG_CAN_MCUX_FLEXCAN_FD
	}
#endif /* CONFIG_CAN_MCUX_FLEXCAN_FD */

	return status;
}

static void mcux_flexcan_mb_stop(const struct device *dev, int alloc)
{
	__maybe_unused const struct mcux_flexcan_config *config = dev->config;
	struct mcux_flexcan_data *data = dev->data;
	CAN_Type *base = get_base(dev);

	__ASSERT_NO_MSG(alloc >= 0 && alloc < config->rx_mb);

#ifdef CONFIG_CAN_MCUX_FLEXCAN_FD
	if ((data->common.mode & CAN_MODE_FD) != 0U) {
		FLEXCAN_TransferFDAbortReceive(base, &data->handle,
					       ALLOC_IDX_TO_RXMB_IDX(alloc));
		FLEXCAN_SetFDRxMbConfig(base, ALLOC_IDX_TO_RXMB_IDX(alloc),
					NULL, false);
		} else {
#endif /* CONFIG_CAN_MCUX_FLEXCAN_FD */
			FLEXCAN_TransferAbortReceive(base, &data->handle,
						     ALLOC_IDX_TO_RXMB_IDX(alloc));
			FLEXCAN_SetRxMbConfig(base, ALLOC_IDX_TO_RXMB_IDX(alloc),
					      NULL, false);
#ifdef CONFIG_CAN_MCUX_FLEXCAN_FD
		}
#endif /* CONFIG_CAN_MCUX_FLEXCAN_FD */
}

static int mcux_flexcan_start(const struct device *dev)
{
	const struct mcux_flexcan_config *config = dev->config;
	struct mcux_flexcan_data *data = dev->data;
	CAN_Type *base = get_base(dev);
	int err;

	if (data->common.started) {
		return -EALREADY;
	}

	if (config->common.phy != NULL) {
		err = can_transceiver_enable(config->common.phy, data->common.mode);
		if (err != 0) {
			LOG_ERR("failed to enable CAN transceiver (err %d)", err);
			return err;
		}
	}

	/* Reset statistics and clear error counters */
	CAN_STATS_RESET(dev);
	base->ECR &= ~(CAN_ECR_TXERRCNT_MASK | CAN_ECR_RXERRCNT_MASK);

#ifdef CONFIG_CAN_MCUX_FLEXCAN_FD
	status_t status;
	int alloc;

	if (config->enhanced_rx_fifo) {
		k_mutex_lock(&data->rx_mutex, K_FOREVER);
		(void)mcux_flexcan_erx_rebuild(dev);
		k_mutex_unlock(&data->rx_mutex);
	} else if (config->flexcan_fd) {
		/* Re-add all RX filters using current mode */
		k_mutex_lock(&data->rx_mutex, K_FOREVER);

		for (alloc = RX_START_IDX; alloc < config->rx_mb; alloc++) {
			if (atomic_test_bit(data->rx_allocs, alloc)) {
				status = mcux_flexcan_mb_start(dev, alloc);
				if (status != kStatus_Success) {
					LOG_ERR("Failed to re-add rx filter id %d (err = %d)",
						alloc, status);
					k_mutex_unlock(&data->rx_mutex);
					return -EIO;
				}
			}
		}

		k_mutex_unlock(&data->rx_mutex);
	}
#endif /* CONFIG_CAN_MCUX_FLEXCAN_FD */

	/* Enter freeze mode to configure bit timing registers */
	FLEXCAN_EnterFreezeMode(base);

	/* Configure bit timing registers */
#ifdef CONFIG_CAN_MCUX_FLEXCAN_FD
	if (config->flexcan_fd) {
		mcux_flexcan_set_bit_timing_registers(dev, &data->timing, &data->timing_data);
	} else {
		mcux_flexcan_set_bit_timing_registers(dev, &data->timing, NULL);
	}
#else
	mcux_flexcan_set_bit_timing_registers(dev, &data->timing, NULL);
#endif /* CONFIG_CAN_MCUX_FLEXCAN_FD */

	/* Exit freeze mode to start operation */
	FLEXCAN_ExitFreezeMode(base);

	data->common.started = true;

	return 0;
}

static int mcux_flexcan_stop(const struct device *dev)
{
	const struct mcux_flexcan_config *config = dev->config;
	struct mcux_flexcan_data *data = dev->data;
	CAN_Type *base = get_base(dev);
	can_tx_callback_t function;
	void *arg;
	int alloc;
	int err;

	if (!data->common.started) {
		return -EALREADY;
	}

	data->common.started = false;

	/* Abort any pending TX frames before entering freeze mode */
	for (alloc = 0; alloc < config->tx_mb; alloc++) {
		function = data->tx_cbs[alloc].function;
		arg = data->tx_cbs[alloc].arg;

		if (atomic_test_and_clear_bit(data->tx_allocs, alloc)) {
#ifdef CONFIG_CAN_MCUX_FLEXCAN_FD
			if ((data->common.mode & CAN_MODE_FD) != 0U) {
				FLEXCAN_TransferFDAbortSend(base, &data->handle,
							    ALLOC_IDX_TO_TXMB_IDX(alloc));
			} else {
#endif /* CONFIG_CAN_MCUX_FLEXCAN_FD */
				FLEXCAN_TransferAbortSend(base, &data->handle,
							  ALLOC_IDX_TO_TXMB_IDX(alloc));
#ifdef CONFIG_CAN_MCUX_FLEXCAN_FD
			}
#endif /* CONFIG_CAN_MCUX_FLEXCAN_FD */

			function(dev, -ENETDOWN, arg);
			k_sem_give(&data->tx_allocs_sem);
		}
	}

	FLEXCAN_EnterFreezeMode(base);

	if (UTIL_AND(IS_ENABLED(CONFIG_CAN_MCUX_FLEXCAN_FD), config->flexcan_fd)) {
		/*
		 * Remove all RX filters and re-add them in start() since the mode may change
		 * between stop()/start().
		 */
		k_mutex_lock(&data->rx_mutex, K_FOREVER);

		for (alloc = RX_START_IDX; alloc < config->rx_mb; alloc++) {
			if (atomic_test_bit(data->rx_allocs, alloc)) {
				mcux_flexcan_mb_stop(dev, alloc);
			}
		}

		k_mutex_unlock(&data->rx_mutex);
	}

	if (config->common.phy != NULL) {
		err = can_transceiver_disable(config->common.phy);
		if (err != 0) {
			LOG_ERR("failed to disable CAN transceiver (err %d)", err);
			return err;
		}
	}

	return 0;
}

#ifdef CONFIG_CAN_MCUX_FLEXCAN_FD
static void mcux_flexcan_set_tdc(const struct device *dev, can_mode_t mode)
{
	const struct mcux_flexcan_config *config = dev->config;
	CAN_Type *base = get_base(dev);

	/* Transceiver Delay Compensation must be disabled in loopback mode */
	if (config->timing_registers == CAN_FLEXCAN_TIMING_REGISTERS_ENCBT) {
#ifdef CAN_ETDC_ETDCEN_MASK
		if ((mode & CAN_MODE_LOOPBACK) != 0) {
			base->ETDC &= ~(CAN_ETDC_ETDCEN_MASK);
		} else {
			base->ETDC |= CAN_ETDC_ETDCEN_MASK;
		}
#endif /* CAN_ETDC_ETDCEN_MASK */
	} else {
#ifdef CAN_FDCTRL_TDCEN_MASK
		if ((mode & CAN_MODE_LOOPBACK) != 0) {
			base->FDCTRL &= ~(CAN_FDCTRL_TDCEN_MASK);
		} else {
			base->FDCTRL |= CAN_FDCTRL_TDCEN_MASK;
		}
#endif /* CAN_FDCTRL_TDCEN_MASK */
	}
}
#endif /* CONFIG_CAN_MCUX_FLEXCAN_FD */

static int mcux_flexcan_set_mode(const struct device *dev, can_mode_t mode)
{
	can_mode_t supported = CAN_MODE_LOOPBACK | CAN_MODE_LISTENONLY | CAN_MODE_3_SAMPLES;
#ifdef CONFIG_CAN_MCUX_FLEXCAN_FD
	const struct mcux_flexcan_config *config = dev->config;
#endif
	CAN_Type *base = get_base(dev);
	struct mcux_flexcan_data *data = dev->data;
	uint32_t ctrl1;
	uint32_t mcr;

	if (data->common.started) {
		return -EBUSY;
	}

	if (IS_ENABLED(CONFIG_CAN_MANUAL_RECOVERY_MODE)) {
		supported |= CAN_MODE_MANUAL_RECOVERY;
	}

	if (UTIL_AND(IS_ENABLED(CONFIG_CAN_MCUX_FLEXCAN_FD), config->flexcan_fd)) {
		supported |= CAN_MODE_FD;
	}

	if ((mode & ~(supported)) != 0) {
		LOG_ERR("unsupported mode: 0x%08x", mode);
		return -ENOTSUP;
	}

	if ((mode & CAN_MODE_FD) != 0 && (mode & CAN_MODE_3_SAMPLES) != 0) {
		LOG_ERR("triple sampling is not supported in CAN FD mode");
		return -ENOTSUP;
	}

	ctrl1 = base->CTRL1;
	mcr = base->MCR;

	if ((mode & CAN_MODE_LOOPBACK) != 0) {
		/* Enable loopback and self-reception */
		ctrl1 |= CAN_CTRL1_LPB_MASK;
		mcr &= ~(CAN_MCR_SRXDIS_MASK);
	} else {
		/* Disable loopback and self-reception */
		ctrl1 &= ~(CAN_CTRL1_LPB_MASK);
		mcr |= CAN_MCR_SRXDIS_MASK;
	}

	if ((mode & CAN_MODE_LISTENONLY) != 0) {
		/* Enable listen-only mode */
		ctrl1 |= CAN_CTRL1_LOM_MASK;
	} else {
		/* Disable listen-only mode */
		ctrl1 &= ~(CAN_CTRL1_LOM_MASK);
	}

	if ((mode & CAN_MODE_3_SAMPLES) != 0) {
		/* Enable triple sampling mode */
		ctrl1 |= CAN_CTRL1_SMP_MASK;
	} else {
		/* Disable triple sampling mode */
		ctrl1 &= ~(CAN_CTRL1_SMP_MASK);
	}

	if (IS_ENABLED(CONFIG_CAN_MANUAL_RECOVERY_MODE)) {
		if ((mode & CAN_MODE_MANUAL_RECOVERY) != 0) {
			/* Disable auto-recovery from bus-off */
			ctrl1 |= CAN_CTRL1_BOFFREC_MASK;
		} else {
			/* Enable auto-recovery from bus-off */
			ctrl1 &= ~(CAN_CTRL1_BOFFREC_MASK);
		}
	}

#ifdef CONFIG_CAN_MCUX_FLEXCAN_FD
	if (config->flexcan_fd) {
		if ((mode & CAN_MODE_FD) != 0) {
			/* Enable CAN FD mode */
			mcr |= CAN_MCR_FDEN_MASK;

			mcux_flexcan_set_tdc(dev, mode);
		} else {
			/* Disable CAN FD mode */
			mcr &= ~(CAN_MCR_FDEN_MASK);
		}
	}
#endif /* CONFIG_CAN_MCUX_FLEXCAN_FD */

	base->CTRL1 = ctrl1;
	base->MCR = mcr;

	data->common.mode = mode;

	return 0;
}

static void mcux_flexcan_from_can_frame(const struct can_frame *src,
					flexcan_frame_t *dest)
{
	memset(dest, 0, sizeof(*dest));

	if ((src->flags & CAN_FRAME_IDE) != 0) {
		dest->format = kFLEXCAN_FrameFormatExtend;
		dest->id = FLEXCAN_ID_EXT(src->id);
	} else {
		dest->format = kFLEXCAN_FrameFormatStandard;
		dest->id = FLEXCAN_ID_STD(src->id);
	}

	if ((src->flags & CAN_FRAME_RTR) != 0) {
		dest->type = kFLEXCAN_FrameTypeRemote;
	} else {
		dest->type = kFLEXCAN_FrameTypeData;
		dest->dataWord0 = sys_cpu_to_be32(src->data_32[0]);
		dest->dataWord1 = sys_cpu_to_be32(src->data_32[1]);
	}

	dest->length = src->dlc;
}

static void mcux_flexcan_to_can_frame(const flexcan_frame_t *src,
				      struct can_frame *dest)
{
	memset(dest, 0, sizeof(*dest));

	if (src->format == kFLEXCAN_FrameFormatStandard) {
		dest->id = FLEXCAN_ID_TO_CAN_ID_STD(src->id);
	} else {
		dest->flags |= CAN_FRAME_IDE;
		dest->id = FLEXCAN_ID_TO_CAN_ID_EXT(src->id);
	}

	if (src->type == kFLEXCAN_FrameTypeRemote) {
		dest->flags |= CAN_FRAME_RTR;
	} else {
		dest->data_32[0] = sys_be32_to_cpu(src->dataWord0);
		dest->data_32[1] = sys_be32_to_cpu(src->dataWord1);
	}

	dest->dlc = src->length;
#ifdef CONFIG_CAN_RX_TIMESTAMP
	dest->timestamp = src->timestamp;
#endif /* CAN_RX_TIMESTAMP */
}

#ifdef CONFIG_CAN_MCUX_FLEXCAN_FD
static void mcux_flexcan_fd_from_can_frame(const struct can_frame *src,
					   flexcan_fd_frame_t *dest)
{
	int i;

	memset(dest, 0, sizeof(*dest));

	if ((src->flags & CAN_FRAME_IDE) != 0) {
		dest->format = kFLEXCAN_FrameFormatExtend;
		dest->id = FLEXCAN_ID_EXT(src->id);
	} else {
		dest->format = kFLEXCAN_FrameFormatStandard;
		dest->id = FLEXCAN_ID_STD(src->id);
	}

	if ((src->flags & CAN_FRAME_RTR) != 0) {
		dest->type = kFLEXCAN_FrameTypeRemote;
	} else {
		dest->type = kFLEXCAN_FrameTypeData;

		for (i = 0; i < ARRAY_SIZE(dest->dataWord); i++) {
			dest->dataWord[i] = sys_cpu_to_be32(src->data_32[i]);
		}
	}

	if ((src->flags & CAN_FRAME_FDF) != 0) {
		dest->edl = 1;
	}

	if ((src->flags & CAN_FRAME_BRS) != 0) {
		dest->brs = 1;
	}

	dest->length = src->dlc;
}

static void mcux_flexcan_fd_to_can_frame(const flexcan_fd_frame_t *src,
					 struct can_frame *dest)
{
	int i;

	memset(dest, 0, sizeof(*dest));

	if (src->format == kFLEXCAN_FrameFormatStandard) {
		dest->id = FLEXCAN_ID_TO_CAN_ID_STD(src->id);
	} else {
		dest->flags |= CAN_FRAME_IDE;
		dest->id = FLEXCAN_ID_TO_CAN_ID_EXT(src->id);
	}

	if (src->type == kFLEXCAN_FrameTypeRemote) {
		dest->flags |= CAN_FRAME_RTR;
	} else {
		for (i = 0; i < ARRAY_SIZE(dest->data_32); i++) {
			dest->data_32[i] = sys_be32_to_cpu(src->dataWord[i]);
		}
	}

	if (src->edl != 0) {
		dest->flags |= CAN_FRAME_FDF;
	}

	if (src->brs != 0) {
		dest->flags |= CAN_FRAME_BRS;
	}

	if (src->esi != 0) {
		dest->flags |= CAN_FRAME_ESI;
	}

	dest->dlc = src->length;

#ifdef CONFIG_CAN_RX_TIMESTAMP
	dest->timestamp = src->timestamp;
#endif /* CAN_RX_TIMESTAMP */
}
#endif /* CONFIG_CAN_MCUX_FLEXCAN_FD */

static void mcux_flexcan_can_filter_to_mbconfig(const struct can_filter *src,
						flexcan_rx_mb_config_t *dest,
						uint32_t *mask)
{
	static const uint32_t ide_mask = 1U;
	static const uint32_t rtr_mask = !IS_ENABLED(CONFIG_CAN_ACCEPT_RTR);

	if ((src->flags & CAN_FILTER_IDE) != 0) {
		dest->format = kFLEXCAN_FrameFormatExtend;
		dest->id = FLEXCAN_ID_EXT(src->id);
		*mask = FLEXCAN_RX_MB_EXT_MASK(src->mask, rtr_mask, ide_mask);
	} else {
		dest->format = kFLEXCAN_FrameFormatStandard;
		dest->id = FLEXCAN_ID_STD(src->id);
		*mask = FLEXCAN_RX_MB_STD_MASK(src->mask, rtr_mask, ide_mask);
	}

	dest->type = kFLEXCAN_FrameTypeData;
}

static int mcux_flexcan_get_state(const struct device *dev, enum can_state *state,
				  struct can_bus_err_cnt *err_cnt)
{
	struct mcux_flexcan_data *data = dev->data;
	CAN_Type *base = get_base(dev);
	uint64_t status_flags;

	if (state != NULL) {
		if (!data->common.started) {
			*state = CAN_STATE_STOPPED;
		} else {
			status_flags = FLEXCAN_GetStatusFlags(base);

			if ((status_flags & CAN_ESR1_FLTCONF(2)) != 0U) {
				*state = CAN_STATE_BUS_OFF;
			} else if ((status_flags & CAN_ESR1_FLTCONF(1)) != 0U) {
				*state = CAN_STATE_ERROR_PASSIVE;
			} else if ((status_flags &
				(kFLEXCAN_TxErrorWarningFlag | kFLEXCAN_RxErrorWarningFlag)) != 0) {
				*state = CAN_STATE_ERROR_WARNING;
			} else {
				*state = CAN_STATE_ERROR_ACTIVE;
			}
		}
	}

	if (err_cnt != NULL) {
		FLEXCAN_GetBusErrCount(base, &err_cnt->tx_err_cnt,
				       &err_cnt->rx_err_cnt);
	}

	return 0;
}

static int mcux_flexcan_send(const struct device *dev,
			     const struct can_frame *frame,
			     k_timeout_t timeout,
			     can_tx_callback_t callback, void *user_data)
{
	const struct mcux_flexcan_config *config = dev->config;
	struct mcux_flexcan_data *data = dev->data;
	CAN_Type *base = get_base(dev);
	flexcan_mb_transfer_t xfer;
	enum can_state state;
	status_t status = kStatus_Fail;
	uint8_t max_dlc = CAN_MAX_DLC;
	int alloc;

	if (UTIL_AND(IS_ENABLED(CONFIG_CAN_MCUX_FLEXCAN_FD),
		     ((data->common.mode & CAN_MODE_FD) != 0U))) {
		if ((frame->flags & ~(CAN_FRAME_IDE | CAN_FRAME_RTR |
				      CAN_FRAME_FDF | CAN_FRAME_BRS)) != 0) {
			LOG_ERR("unsupported CAN frame flags 0x%02x", frame->flags);
			return -ENOTSUP;
		}

		if ((frame->flags & CAN_FRAME_FDF) != 0) {
			max_dlc = CANFD_MAX_DLC;
		}

#ifdef CONFIG_CAN_MCUX_FLEXCAN_FD
		if (can_dlc_to_bytes(frame->dlc) > config->fd_mb_payload_size) {
			LOG_ERR("frame of %d bytes exceeds the %d byte message buffer",
				can_dlc_to_bytes(frame->dlc), config->fd_mb_payload_size);
			return -EINVAL;
		}
#endif /* CONFIG_CAN_MCUX_FLEXCAN_FD */
	} else {
		if ((frame->flags & ~(CAN_FRAME_IDE | CAN_FRAME_RTR)) != 0) {
			LOG_ERR("unsupported CAN frame flags 0x%02x", frame->flags);
			return -ENOTSUP;
		}
	}

	if (frame->dlc > max_dlc) {
		LOG_ERR("DLC of %d exceeds maximum (%d)", frame->dlc, max_dlc);
		return -EINVAL;
	}

	if (!data->common.started) {
		return -ENETDOWN;
	}

	(void)mcux_flexcan_get_state(dev, &state, NULL);
	if (state == CAN_STATE_BUS_OFF) {
		LOG_DBG("Transmit failed, bus-off");
		return -ENETUNREACH;
	}

	if (k_sem_take(&data->tx_allocs_sem, timeout) != 0) {
		return -EAGAIN;
	}

	for (alloc = 0; alloc < config->tx_mb; alloc++) {
		if (!atomic_test_and_set_bit(data->tx_allocs, alloc)) {
			break;
		}
	}

	data->tx_cbs[alloc].function = callback;
	data->tx_cbs[alloc].arg = user_data;
	xfer.mbIdx = ALLOC_IDX_TO_TXMB_IDX(alloc);

#ifdef CONFIG_CAN_MCUX_FLEXCAN_FD
	if ((data->common.mode & CAN_MODE_FD) != 0U) {
		FLEXCAN_SetFDTxMbConfig(base, xfer.mbIdx, true);
	} else {
#endif /* CONFIG_CAN_MCUX_FLEXCAN_FD */
		FLEXCAN_SetTxMbConfig(base, xfer.mbIdx, true);
#ifdef CONFIG_CAN_MCUX_FLEXCAN_FD
	}
#endif /* CONFIG_CAN_MCUX_FLEXCAN_FD */

	k_mutex_lock(&data->tx_mutex, K_FOREVER);
	config->irq_disable_func();

#ifdef CONFIG_CAN_MCUX_FLEXCAN_FD
	if ((data->common.mode & CAN_MODE_FD) != 0U) {
		flexcan_fd_frame_t flexcan_frame;

		mcux_flexcan_fd_from_can_frame(frame, &flexcan_frame);
		xfer.framefd = &flexcan_frame;
		status = FLEXCAN_TransferFDSendNonBlocking(base, &data->handle, &xfer);
	} else {
#endif /* CONFIG_CAN_MCUX_FLEXCAN_FD */
		flexcan_frame_t flexcan_frame;

		mcux_flexcan_from_can_frame(frame, &flexcan_frame);
		xfer.frame = &flexcan_frame;
		status = FLEXCAN_TransferSendNonBlocking(base, &data->handle, &xfer);
#ifdef CONFIG_CAN_MCUX_FLEXCAN_FD
	}
#endif /* CONFIG_CAN_MCUX_FLEXCAN_FD */

	config->irq_enable_func();
	k_mutex_unlock(&data->tx_mutex);
	if (status != kStatus_Success) {
		return -EIO;
	}

	return 0;
}

#ifdef MCUX_FLEXCAN_ERX_FIFO
/* Extended elements take two words and must precede the standard ones, and
 * their count is a register field, so the table is rebuilt rather than edited.
 */
static int mcux_flexcan_erx_rebuild(const struct device *dev)
{
	const struct mcux_flexcan_config *config = dev->config;
	struct mcux_flexcan_data *data = dev->data;
	CAN_Type *base = get_base(dev);
	flexcan_enhanced_rx_fifo_config_t fifo = {0};
	unsigned int words = 0U;
	unsigned int ext = 0U;
	int alloc;

	memset(data->erx_elem_alloc, FLEXCAN_ERX_NO_ALLOC, sizeof(data->erx_elem_alloc));

	for (alloc = RX_START_IDX; alloc < config->rx_mb; alloc++) {
		const struct can_filter *filter = &data->rx_cbs[alloc].filter;

		if (!atomic_test_bit(data->rx_allocs, alloc) ||
		    (filter->flags & CAN_FILTER_IDE) == 0U) {
			continue;
		}

		if (words + 2U > FLEXCAN_ERX_ELEMENTS) {
			return -ENOSPC;
		}

		data->erx_table[words] =
			FLEXCAN_ENHANCED_RX_FIFO_EXT_MASK_AND_FILTER_LOW(filter->id, 0U);
		data->erx_table[words + 1U] =
			FLEXCAN_ENHANCED_RX_FIFO_EXT_MASK_AND_FILTER_HIGH(filter->mask, 0U);
		data->erx_elem_alloc[words] = (uint8_t)alloc;
		data->erx_elem_alloc[words + 1U] = (uint8_t)alloc;
		words += 2U;
		ext++;
	}

	for (alloc = RX_START_IDX; alloc < config->rx_mb; alloc++) {
		const struct can_filter *filter = &data->rx_cbs[alloc].filter;

		if (!atomic_test_bit(data->rx_allocs, alloc) ||
		    (filter->flags & CAN_FILTER_IDE) != 0U) {
			continue;
		}

		if (words + 1U > FLEXCAN_ERX_ELEMENTS) {
			return -ENOSPC;
		}

		data->erx_table[words] = FLEXCAN_ENHANCED_RX_FIFO_STD_MASK_AND_FILTER(
			filter->id, 0U, filter->mask, 0U);
		data->erx_elem_alloc[words] = (uint8_t)alloc;
		words++;
	}

	if (words == 0U) {
		FLEXCAN_SetEnhancedRxFifoConfig(base, NULL, false);
		if (!data->common.started) {
			FLEXCAN_EnterFreezeMode(base);
		}

		return 0;
	}

	/* Pad to a whole pair with an element that matches nothing. */
	if ((words & 1U) != 0U) {
		data->erx_table[words] = 0xFFFFFFFFU;
		words++;
	}

	fifo.idFilterTable = data->erx_table;
	fifo.idFilterPairNum = (uint8_t)(words / 2U);
	fifo.extendIdFilterNum = (uint8_t)ext;
	fifo.fifoWatermark = 0U;
	fifo.dmaPerReadLength = kFLEXCAN_19WordPerRead;
	fifo.priority = kFLEXCAN_RxFifoPrioHigh;

	FLEXCAN_SetEnhancedRxFifoConfig(base, &fifo, true);
	FLEXCAN_EnableInterrupts(base, (uint64_t)kFLEXCAN_ERxFifoDataAvlInterruptEnable |
					(uint64_t)kFLEXCAN_ERxFifoOverflowInterruptEnable);

	/* Configuring the FIFO exits freeze mode, which must not start the bus. */
	if (!data->common.started) {
		FLEXCAN_EnterFreezeMode(base);
	}

	return 0;
}

static void mcux_flexcan_erx_drain(const struct device *dev)
{
	struct mcux_flexcan_data *data = dev->data;
	CAN_Type *base = get_base(dev);
	struct can_frame frame;
	unsigned int pass;

	if ((FLEXCAN_GetStatusFlags(base) &
	     (uint64_t)kFLEXCAN_ERxFifoOverflowIntFlag) != 0U) {
		CAN_STATS_RX_OVERRUN_INC(dev);
		FLEXCAN_ClearStatusFlags(base, (uint64_t)kFLEXCAN_ERxFifoOverflowIntFlag);
	}

	for (pass = 0U; pass < FLEXCAN_ERX_DRAIN_MAX; pass++) {
		can_rx_callback_t function;
		uint32_t elem;
		uint8_t alloc;
		void *arg;

		/* The read reports only that the FIFO is enabled, not that it
		 * holds a frame. The data available flag is the real test.
		 */
		if ((FLEXCAN_GetStatusFlags(base) &
		     (uint64_t)kFLEXCAN_ERxFifoDataAvlIntFlag) == 0U) {
			break;
		}

		if (FLEXCAN_ReadEnhancedRxFifo(base, &data->erx_frame) != kStatus_Success) {
			break;
		}

		elem = data->erx_frame.idhit;
		if (elem >= FLEXCAN_ERX_ELEMENTS) {
			continue;
		}

		alloc = data->erx_elem_alloc[elem];
		if (alloc == FLEXCAN_ERX_NO_ALLOC ||
		    !atomic_test_bit(data->rx_allocs, alloc)) {
			continue;
		}

		function = data->rx_cbs[alloc].function;
		arg = data->rx_cbs[alloc].arg;
		if (function == NULL) {
			continue;
		}

		mcux_flexcan_fd_to_can_frame(&data->erx_frame, &frame);
		function(dev, &frame, arg);
	}

	FLEXCAN_ClearStatusFlags(base, (uint64_t)kFLEXCAN_ERxFifoWatermarkIntFlag);
}
#endif /* MCUX_FLEXCAN_ERX_FIFO */

static int mcux_flexcan_add_rx_filter(const struct device *dev,
				      can_rx_callback_t callback,
				      void *user_data,
				      const struct can_filter *filter)
{
	const struct mcux_flexcan_config *config = dev->config;
	struct mcux_flexcan_data *data = dev->data;
	CAN_Type *base = get_base(dev);
	status_t status;
	uint32_t mask;
	int alloc = -ENOSPC;
	int i;
#ifdef CONFIG_CAN_MCUX_FLEXCAN_FD
	int err;
#endif /* CONFIG_CAN_MCUX_FLEXCAN_FD */

	if ((filter->flags & ~(CAN_FILTER_IDE)) != 0) {
		LOG_ERR("unsupported CAN filter flags 0x%02x", filter->flags);
		return -ENOTSUP;
	}

	k_mutex_lock(&data->rx_mutex, K_FOREVER);

	/* Find and allocate RX message buffer */
	for (i = RX_START_IDX; i < config->rx_mb; i++) {
		if (!atomic_test_and_set_bit(data->rx_allocs, i)) {
			alloc = i;
			break;
		}
	}

	if (alloc == -ENOSPC) {
		goto unlock;
	}

	mcux_flexcan_can_filter_to_mbconfig(filter, &data->rx_cbs[alloc].mb_config,
					    &mask);

	data->rx_cbs[alloc].arg = user_data;
	data->rx_cbs[alloc].function = callback;
#ifdef CONFIG_CAN_MCUX_FLEXCAN_FD
	data->rx_cbs[alloc].filter = *filter;

	if (config->enhanced_rx_fifo) {
		err = mcux_flexcan_erx_rebuild(dev);
		if (err != 0) {
			atomic_clear_bit(data->rx_allocs, alloc);
			alloc = err;
		}

		goto unlock;
	}
#endif /* CONFIG_CAN_MCUX_FLEXCAN_FD */

	/* The indidual RX mask registers can only be written in freeze mode */
	FLEXCAN_EnterFreezeMode(base);
	base->RXIMR[ALLOC_IDX_TO_RXMB_IDX(alloc)] = mask;

	if (data->common.started) {
		FLEXCAN_ExitFreezeMode(base);
	}

#ifdef CONFIG_CAN_MCUX_FLEXCAN_FD
	/* Defer starting FlexCAN FD MBs unless started */
	if (!config->flexcan_fd || data->common.started) {
#endif /* CONFIG_CAN_MCUX_FLEXCAN_FD */
		status = mcux_flexcan_mb_start(dev, alloc);
		if (status != kStatus_Success) {
			LOG_ERR("Failed to start rx for filter id %d (err = %d)",
				alloc, status);
			alloc = -ENOSPC;
		}
#ifdef CONFIG_CAN_MCUX_FLEXCAN_FD
	}
#endif /* CONFIG_CAN_MCUX_FLEXCAN_FD */

unlock:
	k_mutex_unlock(&data->rx_mutex);

	return alloc;
}

#ifdef CONFIG_CAN_MANUAL_RECOVERY_MODE
static int mcux_flexcan_recover(const struct device *dev, k_timeout_t timeout)
{
	struct mcux_flexcan_data *data = dev->data;
	CAN_Type *base = get_base(dev);
	enum can_state state;
	uint64_t start_time;
	int ret = 0;

	if (!data->common.started) {
		return -ENETDOWN;
	}

	if ((data->common.mode & CAN_MODE_MANUAL_RECOVERY) == 0U) {
		return -ENOTSUP;
	}

	(void)mcux_flexcan_get_state(dev, &state, NULL);
	if (state != CAN_STATE_BUS_OFF) {
		return 0;
	}

	start_time = k_uptime_ticks();
	base->CTRL1 &= ~CAN_CTRL1_BOFFREC_MASK;

	if (!K_TIMEOUT_EQ(timeout, K_NO_WAIT)) {
		(void)mcux_flexcan_get_state(dev, &state, NULL);

		while (state == CAN_STATE_BUS_OFF) {
			if (!K_TIMEOUT_EQ(timeout, K_FOREVER) &&
			    k_uptime_ticks() - start_time >= timeout.ticks) {
				ret = -EAGAIN;
			}

			(void)mcux_flexcan_get_state(dev, &state, NULL);
		}
	}

	base->CTRL1 |= CAN_CTRL1_BOFFREC_MASK;

	return ret;
}
#endif /* CONFIG_CAN_MANUAL_RECOVERY_MODE */

static void mcux_flexcan_remove_rx_filter(const struct device *dev, int filter_id)
{
	const struct mcux_flexcan_config *config = dev->config;
	struct mcux_flexcan_data *data = dev->data;

	if (filter_id < 0 || filter_id >= config->rx_mb) {
		LOG_ERR("filter ID %d out of bounds", filter_id);
		return;
	}

	k_mutex_lock(&data->rx_mutex, K_FOREVER);

	if (atomic_test_and_clear_bit(data->rx_allocs, filter_id)) {
#ifdef CONFIG_CAN_MCUX_FLEXCAN_FD
		if (config->enhanced_rx_fifo) {
			(void)mcux_flexcan_erx_rebuild(dev);
		} else if (!config->flexcan_fd || data->common.started) {
			/* Stop FlexCAN FD MBs unless already in stopped mode */
			mcux_flexcan_mb_stop(dev, filter_id);
		}
#else
		mcux_flexcan_mb_stop(dev, filter_id);
#endif /* CONFIG_CAN_MCUX_FLEXCAN_FD */

		data->rx_cbs[filter_id].function = NULL;
		data->rx_cbs[filter_id].arg = NULL;
	} else {
		LOG_WRN("Filter ID %d already detached", filter_id);
	}

	k_mutex_unlock(&data->rx_mutex);
}

static inline void mcux_flexcan_transfer_error_status(const struct device *dev,
						      uint64_t error)
{
	const struct mcux_flexcan_config *config = dev->config;
	struct mcux_flexcan_data *data = dev->data;
	CAN_Type *base = get_base(dev);
	can_tx_callback_t function;
	void *arg;
	int alloc;
	enum can_state state;
	struct can_bus_err_cnt err_cnt;

	if ((error & kFLEXCAN_Bit0Error) != 0U) {
		CAN_STATS_BIT0_ERROR_INC(dev);
	}

	if ((error & kFLEXCAN_Bit1Error) != 0U) {
		CAN_STATS_BIT1_ERROR_INC(dev);
	}

	if ((error & kFLEXCAN_AckError) != 0U) {
		CAN_STATS_ACK_ERROR_INC(dev);
	}

	if ((error & kFLEXCAN_StuffingError) != 0U) {
		CAN_STATS_STUFF_ERROR_INC(dev);
	}

	if ((error & kFLEXCAN_FormError) != 0U) {
		CAN_STATS_FORM_ERROR_INC(dev);
	}

	if ((error & kFLEXCAN_CrcError) != 0U) {
		CAN_STATS_CRC_ERROR_INC(dev);
	}

	(void)mcux_flexcan_get_state(dev, &state, &err_cnt);
	if (data->state != state) {
		data->state = state;
		can_fire_state_change_callbacks(dev, state, err_cnt);
	}

	if (state == CAN_STATE_BUS_OFF) {
		/* Abort any pending TX frames in case of bus-off */
		for (alloc = 0; alloc < config->tx_mb; alloc++) {
			/* Copy callback function and argument before clearing bit */
			function = data->tx_cbs[alloc].function;
			arg = data->tx_cbs[alloc].arg;

			if (atomic_test_and_clear_bit(data->tx_allocs, alloc)) {
#ifdef CONFIG_CAN_MCUX_FLEXCAN_FD
				if ((data->common.mode & CAN_MODE_FD) != 0U) {
					FLEXCAN_TransferFDAbortSend(base, &data->handle,
								    ALLOC_IDX_TO_TXMB_IDX(alloc));
				} else {
#endif /* CONFIG_CAN_MCUX_FLEXCAN_FD */
					FLEXCAN_TransferAbortSend(base, &data->handle,
								  ALLOC_IDX_TO_TXMB_IDX(alloc));
#ifdef CONFIG_CAN_MCUX_FLEXCAN_FD
				}
#endif /* CONFIG_CAN_MCUX_FLEXCAN_FD */

				function(dev, -ENETUNREACH, arg);
				k_sem_give(&data->tx_allocs_sem);
			}
		}
	}
}

static inline void mcux_flexcan_transfer_tx_idle(const struct device *dev,
						 uint32_t mb)
{
	struct mcux_flexcan_data *data = dev->data;
	can_tx_callback_t function;
	void *arg;
	int alloc;

	alloc = TX_MBIDX_TO_ALLOC_IDX(mb);

	/* Copy callback function and argument before clearing bit */
	function = data->tx_cbs[alloc].function;
	arg = data->tx_cbs[alloc].arg;

	if (atomic_test_and_clear_bit(data->tx_allocs, alloc)) {
		function(dev, 0, arg);
		k_sem_give(&data->tx_allocs_sem);
	}
}

static inline void mcux_flexcan_transfer_rx_idle(const struct device *dev,
						 uint32_t mb)
{
	struct mcux_flexcan_data *data = dev->data;
	CAN_Type *base = get_base(dev);
	can_rx_callback_t function;
	flexcan_mb_transfer_t xfer;
	struct can_frame frame;
	status_t status = kStatus_Fail;
	void *arg;
	int alloc;

	alloc = RX_MBIDX_TO_ALLOC_IDX(mb);
	function = data->rx_cbs[alloc].function;
	arg = data->rx_cbs[alloc].arg;

	if (atomic_test_bit(data->rx_allocs, alloc)) {
#ifdef CONFIG_CAN_MCUX_FLEXCAN_FD
		if ((data->common.mode & CAN_MODE_FD) != 0U) {
			mcux_flexcan_fd_to_can_frame(&data->rx_cbs[alloc].frame.fd, &frame);
		} else {
#endif /* CONFIG_CAN_MCUX_FLEXCAN_FD */
			mcux_flexcan_to_can_frame(&data->rx_cbs[alloc].frame.classic, &frame);
#ifdef CONFIG_CAN_MCUX_FLEXCAN_FD
		}
#endif /* CONFIG_CAN_MCUX_FLEXCAN_FD */
		function(dev, &frame, arg);

		/* Setup RX message buffer to receive next message */
		xfer.mbIdx = mb;
#ifdef CONFIG_CAN_MCUX_FLEXCAN_FD
		if ((data->common.mode & CAN_MODE_FD) != 0U) {
			xfer.framefd = &data->rx_cbs[alloc].frame.fd;
			status = FLEXCAN_TransferFDReceiveNonBlocking(base,
								      &data->handle,
								      &xfer);
		} else {
#endif /* CONFIG_CAN_MCUX_FLEXCAN_FD */
			xfer.frame = &data->rx_cbs[alloc].frame.classic;
			status = FLEXCAN_TransferReceiveNonBlocking(base,
								    &data->handle,
								    &xfer);
#ifdef CONFIG_CAN_MCUX_FLEXCAN_FD
		}
#endif /* CONFIG_CAN_MCUX_FLEXCAN_FD */

		if (status != kStatus_Success) {
			LOG_ERR("Failed to restart rx for filter id %d "
				"(err = %d)", alloc, status);
		}
	}
}

static FLEXCAN_CALLBACK(mcux_flexcan_transfer_callback)
{
	struct mcux_flexcan_data *data = (struct mcux_flexcan_data *)userData;
	CAN_Type *dev_base = get_base(data->dev);
	/*
	 * The result field can either be a MB index (which is limited to 32 bit
	 * value) or a status flags value, which is 32 bit on some platforms but
	 * 64 on others. To decouple the remaining functions from this, the
	 * result field is always promoted to uint64_t.
	 */
	uint32_t mb = (uint32_t)result;
	uint64_t status_flags = result;

	ARG_UNUSED(base);

	switch (status) {
	case kStatus_FLEXCAN_ErrorStatus:
		mcux_flexcan_transfer_error_status(data->dev, status_flags);
		break;
	case kStatus_FLEXCAN_TxSwitchToRx:
#ifdef CONFIG_CAN_MCUX_FLEXCAN_FD
		if ((data->common.mode & CAN_MODE_FD) != 0U) {
			FLEXCAN_TransferFDAbortReceive(dev_base, &data->handle, mb);
		} else {
#endif /* CONFIG_CAN_MCUX_FLEXCAN_FD */
			FLEXCAN_TransferAbortReceive(dev_base, &data->handle, mb);
#ifdef CONFIG_CAN_MCUX_FLEXCAN_FD
		}
#endif /* CONFIG_CAN_MCUX_FLEXCAN_FD */
		__fallthrough;
	case kStatus_FLEXCAN_TxIdle:
		mcux_flexcan_transfer_tx_idle(data->dev, mb);
		break;
	case kStatus_FLEXCAN_RxOverflow:
		CAN_STATS_RX_OVERRUN_INC(data->dev);
		__fallthrough;
	case kStatus_Fail:
		/* If reading an RX MB failed mark it as idle to be reprocessed. */
		__fallthrough;
	case kStatus_FLEXCAN_RxIdle:
		mcux_flexcan_transfer_rx_idle(data->dev, mb);
		break;
	case kStatus_FLEXCAN_UnHandled:
		/*
		 * Unhandled status during Message Buffer processing.
		 * If result field is 0xFF, it means no message buffer interrupt occurred.
		 */
		break;
	default:
		LOG_WRN("Unhandled status 0x%08x (result = 0x%016llx)",
			status, status_flags);
	}
}

static void mcux_flexcan_isr(const struct device *dev)
{
	const struct mcux_flexcan_config *config = dev->config;
	struct mcux_flexcan_data *data = dev->data;
	CAN_Type *base = get_base(dev);

#ifdef CONFIG_CAN_MCUX_FLEXCAN_FD
	if (config->enhanced_rx_fifo) {
		mcux_flexcan_erx_drain(dev);
	}
#endif /* CONFIG_CAN_MCUX_FLEXCAN_FD */

	FLEXCAN_BusoffErrorHandleIRQ(base, &data->handle);
	FLEXCAN_MbHandleIRQ(base, &data->handle, 0U, config->number_of_mb - 1U);
}

static int mcux_flexcan_init(const struct device *dev)
{
	const struct mcux_flexcan_config *config = dev->config;
	struct mcux_flexcan_data *data = dev->data;
	clock_control_subsys_t clock_cfg =
		config->clock_cfg != NULL ? config->clock_cfg : config->clock_subsys;
	CAN_Type *base;
	flexcan_config_t flexcan_config;
	uint32_t clock_freq;
	int err;

	if (config->common.phy != NULL) {
		if (!device_is_ready(config->common.phy)) {
			LOG_ERR_DEVICE_NOT_READY(config->common.phy);
			return -ENODEV;
		}
	}

	if (!device_is_ready(config->clock_dev)) {
		LOG_ERR_DEVICE_NOT_READY(config->clock_dev);
		return -ENODEV;
	}

	err = clock_control_configure(config->clock_dev, clock_cfg, NULL);
	if (err && (config->clock_cfg != NULL || err != -ENOSYS)) {
		LOG_ERR("Failed to configure clock: %d", err);
		return err;
	}

#if FSL_SDK_DISABLE_DRIVER_CLOCK_CONTROL
	err = clock_control_on(config->clock_dev, config->clock_subsys);
	if (err) {
		LOG_ERR("Failed to enable clock: %d", err);
		return err;
	}
#endif /* FSL_SDK_DISABLE_DRIVER_CLOCK_CONTROL */

	DEVICE_MMIO_NAMED_MAP(dev, flexcan_mmio, K_MEM_CACHE_NONE | K_MEM_DIRECT_MAP);

	LOG_DBG("Message Buffers: %d, RX MB: %d, TX MB: %d",
		 config->number_of_mb, config->rx_mb, config->tx_mb);

	sys_slist_init(&data->common.state_change_callbacks);
	k_mutex_init(&data->rx_mutex);
	k_mutex_init(&data->tx_mutex);
	k_sem_init(&data->tx_allocs_sem, config->tx_mb, config->tx_mb);

	err = can_calc_timing(dev, &data->timing, config->common.bitrate,
			      config->common.sample_point);
	if (err == -EINVAL) {
		LOG_ERR("Can't find timing for given param");
		return -EIO;
	}
	LOG_DBG("Presc: %d, Seg1S1: %d, Seg2: %d",
		 data->timing.prescaler, data->timing.phase_seg1,
		 data->timing.phase_seg2);
	LOG_DBG("Sample-point err : %d", err);

	/* Validate initial timing parameters */
	err = can_set_timing(dev, &data->timing);
	if (err != 0) {
		LOG_ERR("failed to set timing (err %d)", err);
		return -ENODEV;
	}

#ifdef CONFIG_CAN_MCUX_FLEXCAN_FD
	if (config->flexcan_fd) {
		err = can_calc_timing_data(dev, &data->timing_data,
					   config->common.bitrate_data,
					   config->common.sample_point_data);
		if (err == -EINVAL) {
			LOG_ERR("Can't find timing for given param");
			return -EIO;
		}
		LOG_DBG("Presc: %d, Seg1S1: %d, Seg2: %d",
			data->timing_data.prescaler, data->timing_data.phase_seg1,
			data->timing_data.phase_seg2);
		LOG_DBG("Sample-point err : %d", err);

		/* Validate initial data phase timing parameters */
		err = can_set_timing_data(dev, &data->timing_data);
		if (err != 0) {
			LOG_ERR("failed to set data phase timing (err %d)", err);
			return -ENODEV;
		}
	}
#endif /* CONFIG_CAN_MCUX_FLEXCAN_FD */

	err = pinctrl_apply_state(config->pincfg, PINCTRL_STATE_DEFAULT);
	if (err != 0) {
		return err;
	}

	err = mcux_flexcan_get_core_clock(dev, &clock_freq);
	if (err != 0) {
		return -EIO;
	}

	data->dev = dev;

	FLEXCAN_GetDefaultConfig(&flexcan_config);
	flexcan_config.maxMbNum = config->number_of_mb;
	flexcan_config.clkSrc = config->clk_source;
	flexcan_config.baudRate = clock_freq /
	      (1U + data->timing.prop_seg + data->timing.phase_seg1 +
	       data->timing.phase_seg2) / data->timing.prescaler;

#ifdef CONFIG_CAN_MCUX_FLEXCAN_FD
	if (config->flexcan_fd) {
		flexcan_config.baudRateFD = clock_freq /
			(1U + data->timing_data.prop_seg + data->timing_data.phase_seg1 +
			 data->timing_data.phase_seg2) / data->timing_data.prescaler;
	}
#endif /* CONFIG_CAN_MCUX_FLEXCAN_FD */

	flexcan_config.enableIndividMask = true;
	flexcan_config.enableLoopBack = false;
	flexcan_config.disableSelfReception = true;
	/* Initialize in listen-only mode since FLEXCAN_{FD}Init() exits freeze mode */
	flexcan_config.enableListenOnlyMode = true;

	flexcan_config.timingConfig.rJumpwidth = data->timing.sjw - 1U;
	flexcan_config.timingConfig.propSeg = data->timing.prop_seg - 1U;
	flexcan_config.timingConfig.phaseSeg1 = data->timing.phase_seg1 - 1U;
	flexcan_config.timingConfig.phaseSeg2 = data->timing.phase_seg2 - 1U;

	base = get_base(dev);

#ifdef CONFIG_CAN_MCUX_FLEXCAN_FD
	if (config->flexcan_fd) {
		flexcan_config.timingConfig.frJumpwidth = data->timing_data.sjw - 1U;
		flexcan_config.timingConfig.fpropSeg = data->timing_data.prop_seg;
		flexcan_config.timingConfig.fphaseSeg1 = data->timing_data.phase_seg1 - 1U;
		flexcan_config.timingConfig.fphaseSeg2 = data->timing_data.phase_seg2 - 1U;
		flexcan_config.timingConfig.fpreDivider = data->timing_data.prescaler - 1U;

		FLEXCAN_FDInit(base, &flexcan_config, clock_freq, config->fd_mb_size, true);
	} else {
#endif /* CONFIG_CAN_MCUX_FLEXCAN_FD */
		FLEXCAN_Init(base, &flexcan_config, clock_freq);
#ifdef CONFIG_CAN_MCUX_FLEXCAN_FD
	}
#endif /* CONFIG_CAN_MCUX_FLEXCAN_FD */

	FLEXCAN_TransferCreateHandle(base, &data->handle,
				     mcux_flexcan_transfer_callback, data);

	/* Manually enter freeze mode, set normal mode, and clear error counters */
	FLEXCAN_EnterFreezeMode(base);

	/* Reset Bit Timing Expansion configuration */
#ifdef CAN_CBT_BTF_MASK
	if (1 == FSL_FEATURE_FLEXCAN_INSTANCE_HAS_EXTENDED_TIMING_REGISTERn(base)) {
		base->CBT &= ~(CAN_CBT_BTF_MASK);
	}
#endif /* CAN_CBT_BTF_MASK */

#ifdef CAN_CTRL2_BTE_MASK
	base->CTRL2 &= ~(CAN_CTRL2_BTE_MASK);
#endif /* CAN_CTRL2_BTE_MASK */

	/* Set normal mode and clear error counters (already in freeze mode) */
	(void)mcux_flexcan_set_mode(dev, CAN_MODE_NORMAL);
	base->ECR &= ~(CAN_ECR_TXERRCNT_MASK | CAN_ECR_RXERRCNT_MASK);

	config->irq_config_func(dev);

	/* Enable auto-recovery from bus-off */
	base->CTRL1 &= ~(CAN_CTRL1_BOFFREC_MASK);

	(void)mcux_flexcan_get_state(dev, &data->state, NULL);

	return 0;
}

static DEVICE_API(can, mcux_flexcan_api_ctrl1) __maybe_unused = {
	.get_capabilities = mcux_flexcan_get_capabilities,
	.start = mcux_flexcan_start,
	.stop = mcux_flexcan_stop,
	.set_mode = mcux_flexcan_set_mode,
	.set_timing = mcux_flexcan_set_timing,
	.send = mcux_flexcan_send,
	.add_rx_filter = mcux_flexcan_add_rx_filter,
	.remove_rx_filter = mcux_flexcan_remove_rx_filter,
	.get_state = mcux_flexcan_get_state,
#ifdef CONFIG_CAN_MANUAL_RECOVERY_MODE
	.recover = mcux_flexcan_recover,
#endif /* CONFIG_CAN_MANUAL_RECOVERY_MODE */
	.get_core_clock = mcux_flexcan_get_core_clock,
	.get_max_filters = mcux_flexcan_get_max_filters,
	.timing_min = CAN_FLEXCAN_CTRL1_TIMING_MIN_INITIALIZER,
	.timing_max = CAN_FLEXCAN_CTRL1_TIMING_MAX_INITIALIZER,
};

static DEVICE_API(can, mcux_flexcan_api_cbt) __maybe_unused = {
	.get_capabilities = mcux_flexcan_get_capabilities,
	.start = mcux_flexcan_start,
	.stop = mcux_flexcan_stop,
	.set_mode = mcux_flexcan_set_mode,
	.set_timing = mcux_flexcan_set_timing,
	.send = mcux_flexcan_send,
	.add_rx_filter = mcux_flexcan_add_rx_filter,
	.remove_rx_filter = mcux_flexcan_remove_rx_filter,
	.get_state = mcux_flexcan_get_state,
#ifdef CONFIG_CAN_MANUAL_RECOVERY_MODE
	.recover = mcux_flexcan_recover,
#endif /* CONFIG_CAN_MANUAL_RECOVERY_MODE */
	.get_core_clock = mcux_flexcan_get_core_clock,
	.get_max_filters = mcux_flexcan_get_max_filters,
	.timing_min = CAN_FLEXCAN_CBT_TIMING_MIN_INITIALIZER,
	.timing_max = CAN_FLEXCAN_CBT_TIMING_MAX_INITIALIZER,
#ifdef CONFIG_CAN_MCUX_FLEXCAN_FD
	.set_timing_data = mcux_flexcan_set_timing_data,
	.timing_data_min = CAN_FLEXCAN_FDCBT_TIMING_DATA_MIN_INITIALIZER,
	.timing_data_max = CAN_FLEXCAN_FDCBT_TIMING_DATA_MAX_INITIALIZER,
#endif /* CONFIG_CAN_MCUX_FLEXCAN_FD */
};

static DEVICE_API(can, mcux_flexcan_api_encbt) __maybe_unused = {
	.get_capabilities = mcux_flexcan_get_capabilities,
	.start = mcux_flexcan_start,
	.stop = mcux_flexcan_stop,
	.set_mode = mcux_flexcan_set_mode,
	.set_timing = mcux_flexcan_set_timing,
	.send = mcux_flexcan_send,
	.add_rx_filter = mcux_flexcan_add_rx_filter,
	.remove_rx_filter = mcux_flexcan_remove_rx_filter,
	.get_state = mcux_flexcan_get_state,
#ifdef CONFIG_CAN_MANUAL_RECOVERY_MODE
	.recover = mcux_flexcan_recover,
#endif /* CONFIG_CAN_MANUAL_RECOVERY_MODE */
	.get_core_clock = mcux_flexcan_get_core_clock,
	.get_max_filters = mcux_flexcan_get_max_filters,
	.timing_min = CAN_FLEXCAN_ENCBT_TIMING_MIN_INITIALIZER,
	.timing_max = CAN_FLEXCAN_ENCBT_TIMING_MAX_INITIALIZER,
#ifdef CONFIG_CAN_MCUX_FLEXCAN_FD
	.set_timing_data = mcux_flexcan_set_timing_data,
	.timing_data_min = CAN_FLEXCAN_EDCBT_TIMING_DATA_MIN_INITIALIZER,
	.timing_data_max = CAN_FLEXCAN_EDCBT_TIMING_DATA_MAX_INITIALIZER,
#endif /* CONFIG_CAN_MCUX_FLEXCAN_FD */
};

#define FLEXCAN_IRQ_BY_IDX(node_id, prop, idx, cell) \
	DT_IRQ_BY_NAME(node_id, \
		DT_STRING_TOKEN_BY_IDX(node_id, prop, idx), cell)

#define FLEXCAN_IRQ_ENABLE_CODE(node_id, prop, idx) \
	irq_enable(FLEXCAN_IRQ_BY_IDX(node_id, prop, idx, irq));

#define FLEXCAN_IRQ_DISABLE_CODE(node_id, prop, idx) \
	irq_disable(FLEXCAN_IRQ_BY_IDX(node_id, prop, idx, irq));

#define FLEXCAN_IRQ_CONFIG_CODE(node_id, prop, idx) \
	do {								\
		IRQ_CONNECT(FLEXCAN_IRQ_BY_IDX(node_id, prop, idx, irq), \
		FLEXCAN_IRQ_BY_IDX(node_id, prop, idx, priority), \
		mcux_flexcan_isr, \
		DEVICE_DT_GET(node_id), 0); \
		FLEXCAN_IRQ_ENABLE_CODE(node_id, prop, idx); \
	} while (false);

#ifdef CONFIG_CAN_MCUX_FLEXCAN_FD
#define FLEXCAN_MAX_BITRATE(id)							\
	COND_CODE_1(DT_INST_NODE_HAS_COMPAT(id, FLEXCAN_FD_DRV_COMPAT),		\
		    (8000000), (1000000))
#else /* CONFIG_CAN_MCUX_FLEXCAN_FD */
#define FLEXCAN_MAX_BITRATE(id) 1000000
#endif /* !CONFIG_CAN_MCUX_FLEXCAN_FD */

/* Helper: map timing-registers string token to the corresponding driver API struct */
#define FLEXCAN_API_CTRL1  mcux_flexcan_api_ctrl1
#define FLEXCAN_API_CBT    mcux_flexcan_api_cbt
#define FLEXCAN_API_ENCBT  mcux_flexcan_api_encbt

#define FLEXCAN_DRIVER_API(id)							\
	UTIL_CAT(FLEXCAN_API_, DT_INST_STRING_UPPER_TOKEN(id, timing_registers))

/* A 512-byte region holds 32, 21, 12 or 7 buffers at 8, 16, 32 or 64 bytes. */
#define FLEXCAN_INST_FD_PAYLOAD(id) DT_INST_PROP_OR(id, fd_mb_payload_size, 64)

#define FLEXCAN_INST_FD_MB_COUNT(id)						\
	((FLEXCAN_INST_FD_PAYLOAD(id) == 8) ? 32U :				\
	 (FLEXCAN_INST_FD_PAYLOAD(id) == 16) ? 21U :				\
	 (FLEXCAN_INST_FD_PAYLOAD(id) == 32) ? 12U : 7U)

#define FLEXCAN_INST_FD_MB_SIZE(id)						\
	((FLEXCAN_INST_FD_PAYLOAD(id) == 8) ? kFLEXCAN_8BperMB :		\
	 (FLEXCAN_INST_FD_PAYLOAD(id) == 16) ? kFLEXCAN_16BperMB :		\
	 (FLEXCAN_INST_FD_PAYLOAD(id) == 32) ? kFLEXCAN_32BperMB :		\
	 kFLEXCAN_64BperMB)

#define FLEXCAN_INST_NUMBER_OF_MB(id)						\
	COND_CODE_1(UTIL_AND(IS_ENABLED(CONFIG_CAN_MCUX_FLEXCAN_FD),		\
			DT_INST_NODE_HAS_COMPAT(id, FLEXCAN_FD_DRV_COMPAT)),	\
		((DT_INST_PROP(id, number_of_mb) * FLEXCAN_INST_FD_MB_COUNT(id))\
			/ 32U),						\
		(DT_INST_PROP(id, number_of_mb)))

/*
 * RX message buffers (filters) will take up the first N message
 * buffers. The rest are available for TX use.
 */
#define FLEXCAN_INST_MAX_FILTERS(id) \
	DT_INST_PROP_OR(id, max_filters, CONFIG_CAN_MCUX_FLEXCAN_MAX_FILTERS)
#define FLEXCAN_INST_RX_MB(id) (FLEXCAN_INST_MAX_FILTERS(id) + RX_START_IDX)
#define FLEXCAN_INST_TX_MB(id) (FLEXCAN_INST_NUMBER_OF_MB(id) - FLEXCAN_INST_RX_MB(id))

#define FLEXCAN_CLK_SOURCE(id) DT_INST_PROP(id, clk_source)
#define FLEXCAN_CLK_SOURCE_NAME(id) CONCAT(clksrc, FLEXCAN_CLK_SOURCE(id))

#define FLEXCAN_INST_CLOCKS_FROM_CLK_SOURCE(id)							  \
	.clock_dev = DEVICE_DT_GET(DT_INST_CLOCKS_CTLR_BY_NAME(id, FLEXCAN_CLK_SOURCE_NAME(id))), \
	.clock_subsys = (clock_control_subsys_t)						  \
		DT_INST_CLOCKS_CELL_BY_NAME(id, FLEXCAN_CLK_SOURCE_NAME(id), name),		  \
	.clk_source = FLEXCAN_CLK_SOURCE(id)

#define FLEXCAN_INST_CLOCKS_NO_CLK_SOURCE(id)					\
	.clock_dev = DEVICE_DT_GET(DT_INST_CLOCKS_CTLR(id)),			\
	.clock_subsys = (clock_control_subsys_t)DT_INST_CLOCKS_CELL(id, name),	\
	.clk_source = 0U

#define FLEXCAN_INST_CLOCKS(id)                                                                    \
	.clock_cfg = (clock_control_subsys_t)DT_INST_PHA_BY_NAME_OR(id, clocks, source, name, 0),  \
	COND_CODE_1(DT_INST_NODE_HAS_PROP(id, clk_source),			\
		(FLEXCAN_INST_CLOCKS_FROM_CLK_SOURCE(id)),			\
		(FLEXCAN_INST_CLOCKS_NO_CLK_SOURCE(id)))

#define FLEXCAN_CHECK_CLK_SOURCE(id)								\
	IF_ENABLED(DT_INST_NODE_HAS_PROP(id, clk_source),					\
		(BUILD_ASSERT(DT_INST_CLOCKS_HAS_NAME(id, FLEXCAN_CLK_SOURCE_NAME(id)),		\
			"FlexCAN instance " STRINGIFY(id) " clk-source without named clock")))

#define FLEXCAN_CHECK_MAX_FILTER(id)						\
	BUILD_ASSERT(FLEXCAN_INST_NUMBER_OF_MB(id) > FLEXCAN_INST_RX_MB(id),	\
		     "FlexCAN instance " STRINGIFY(id) " number-of-mb ("	\
		     STRINGIFY(FLEXCAN_INST_NUMBER_OF_MB(id))			\
		     ") is too small for required RX filters ("			\
		     STRINGIFY(FLEXCAN_INST_RX_MB(id)) ")")

#define FLEXCAN_DEVICE_INIT_MCUX(id)					\
	PINCTRL_DT_INST_DEFINE(id);					\
	FLEXCAN_CHECK_CLK_SOURCE(id);					\
	FLEXCAN_CHECK_MAX_FILTER(id);					\
									\
	static void mcux_flexcan_irq_config_##id(const struct device *dev); \
	static void mcux_flexcan_irq_enable_##id(void); \
	static void mcux_flexcan_irq_disable_##id(void); \
									\
	static struct mcux_flexcan_rx_callback flexcan_rx_cbs_##id	\
			[FLEXCAN_INST_RX_MB(id)];			\
									\
	static struct mcux_flexcan_tx_callback flexcan_tx_cbs_##id	\
			[FLEXCAN_INST_TX_MB(id)];			\
									\
	static ATOMIC_DEFINE(flexcan_rx_allocs_##id, FLEXCAN_INST_RX_MB(id));	\
									\
	static ATOMIC_DEFINE(flexcan_tx_allocs_##id, FLEXCAN_INST_TX_MB(id));	\
									\
	BUILD_ASSERT(!DT_INST_PROP_OR(id, enhanced_rx_fifo, false) ||		\
		     IS_ENABLED(MCUX_FLEXCAN_ERX_FIFO),				\
		     "enhanced-rx-fifo set on a FlexCAN without one");		\
	static const struct mcux_flexcan_config mcux_flexcan_config_##id = { \
		DEVICE_MMIO_NAMED_ROM_INIT(flexcan_mmio, DT_DRV_INST(id)),	\
		.common = CAN_DT_DRIVER_CONFIG_INST_GET(id, 0, FLEXCAN_MAX_BITRATE(id)), \
		FLEXCAN_INST_CLOCKS(id),				\
		.number_of_mb = FLEXCAN_INST_NUMBER_OF_MB(id),		\
		.rx_mb = FLEXCAN_INST_RX_MB(id),			\
		.tx_mb = FLEXCAN_INST_TX_MB(id),			\
		.max_filters = FLEXCAN_INST_MAX_FILTERS(id),		\
		.timing_registers = DT_INST_ENUM_IDX(id, timing_registers),	\
		IF_ENABLED(CONFIG_CAN_MCUX_FLEXCAN_FD, (		\
			.flexcan_fd = DT_INST_NODE_HAS_COMPAT(id, FLEXCAN_FD_DRV_COMPAT), \
			.fd_mb_size = FLEXCAN_INST_FD_MB_SIZE(id),	\
			.fd_mb_payload_size = FLEXCAN_INST_FD_PAYLOAD(id), \
			.enhanced_rx_fifo =				\
				DT_INST_PROP_OR(id, enhanced_rx_fifo, false), \
		))							\
		.irq_config_func = mcux_flexcan_irq_config_##id,	\
		.irq_enable_func = mcux_flexcan_irq_enable_##id,	\
		.irq_disable_func = mcux_flexcan_irq_disable_##id,	\
		.pincfg = PINCTRL_DT_INST_DEV_CONFIG_GET(id),		\
	};								\
									\
	static struct mcux_flexcan_data mcux_flexcan_data_##id = {	\
		.rx_cbs = flexcan_rx_cbs_##id,				\
		.tx_cbs = flexcan_tx_cbs_##id,				\
		.rx_allocs = flexcan_rx_allocs_##id,			\
		.tx_allocs = flexcan_tx_allocs_##id,			\
	};								\
									\
	CAN_DEVICE_DT_INST_DEFINE(id, mcux_flexcan_init,		\
				  NULL, &mcux_flexcan_data_##id,	\
				  &mcux_flexcan_config_##id,		\
				  POST_KERNEL, CONFIG_CAN_INIT_PRIORITY,\
				  &FLEXCAN_DRIVER_API(id));		\
									\
	static void mcux_flexcan_irq_config_##id(const struct device *dev) \
	{								\
		DT_INST_FOREACH_PROP_ELEM(id, interrupt_names, FLEXCAN_IRQ_CONFIG_CODE); \
	} \
									\
	static void mcux_flexcan_irq_enable_##id(void) \
	{								\
		DT_INST_FOREACH_PROP_ELEM(id, interrupt_names, FLEXCAN_IRQ_ENABLE_CODE); \
	} \
									\
	static void mcux_flexcan_irq_disable_##id(void) \
	{								\
		DT_INST_FOREACH_PROP_ELEM(id, interrupt_names, FLEXCAN_IRQ_DISABLE_CODE); \
	}

DT_INST_FOREACH_STATUS_OKAY(FLEXCAN_DEVICE_INIT_MCUX)
