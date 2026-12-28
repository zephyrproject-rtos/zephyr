/*
 * Copyright 2018, 2024-2026 NXP
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef ZEPHYR_DRIVERS_SPI_SPI_NXP_LPSPI_PRIV_H_
#define ZEPHYR_DRIVERS_SPI_SPI_NXP_LPSPI_PRIV_H_

#include <zephyr/drivers/spi.h>
#include <zephyr/drivers/pinctrl.h>
#include <zephyr/drivers/clock_control.h>
#include <zephyr/drivers/reset.h>
#include <zephyr/pm/device.h>
#include <zephyr/sys/__assert.h>
#include <zephyr/irq.h>

#include "../spi_rtio.h"
#include "../spi_context.h"

#if CONFIG_NXP_LP_FLEXCOMM
#include <zephyr/drivers/mfd/nxp_lp_flexcomm.h>
#endif

/* If any hardware revisions change this, make it into a DT property.
 * DON'T make #ifdefs here by platform.
 */
#define LPSPI_CHIP_SELECT_COUNT   4
#define LPSPI_MIN_FRAME_SIZE_BITS 8

#define LPSPI_INTERRUPT_BITS GENMASK(13, 8)

/* Required by DEVICE_MMIO_NAMED_* macros */
#define DEV_CFG(_dev)  ((const struct lpspi_config *)(_dev)->config)
#define DEV_DATA(_dev) ((struct lpspi_data *)(_dev)->data)

struct lpspi_config {
	DEVICE_MMIO_NAMED_ROM(reg_base);
	const struct device *clock_dev;
	clock_control_subsys_t clock_subsys;
	clock_control_subsys_t clock_cfg;
	void (*irq_config_func)(const struct device *dev);
	uint32_t pcs_sck_delay;
	uint32_t sck_pcs_delay;
	uint32_t transfer_delay;
	const struct pinctrl_dev_config *pincfg;
	struct reset_dt_spec reset;
	uint8_t data_pin_config;
	bool tristate_output;
	uint8_t tx_fifo_size;
	uint8_t rx_fifo_size;
	uint8_t irqn;
	bool init_controller;
};

struct lpspi_data {
	DEVICE_MMIO_NAMED_RAM(reg_base);
	struct spi_context ctx;
	void *driver_data;
	size_t transfer_len;
	uint8_t major_version;
	uint32_t clock_freq;
#ifdef CONFIG_PM_DEVICE
	struct {
		struct k_spinlock lock;
		const struct spi_config *held_config;
		uint32_t cfgr1;
		uint32_t ccr;
		uint32_t tcr;
#ifndef DT_SPI_CTX_HAS_NO_CS_GPIOS
		struct spi_cs_control held_gpio;
#endif
		bool initialized;
		bool configured;
		bool active;
		bool hold_ref;
		bool finishing;
		bool suspended;
		bool power_lost;
		bool restore_tcr;
	} pm;
#endif
};

/* Common helper function to enable or disable the LPSPI module while
 * taking into account ERR051472
 */
static inline void lpspi_enable(LPSPI_Type *base, bool enable)
{
	if (enable) {
		base->CR |= LPSPI_CR_MEN_MASK;
	} else {
		base->CR &= ~LPSPI_CR_MEN_MASK;
		while ((base->CR & LPSPI_CR_MEN_MASK) != 0) {
			/* According to datasheet, should wait for this MEN bit
			 * to clear once idle.
			 */
		}
	}
#if defined(FSL_FEATURE_LPSPI_HAS_ERRATA_051472) && FSL_FEATURE_LPSPI_HAS_ERRATA_051472
	/*
	 * ERR051472: The SR[REF] would assert if software disables the LPSPI module
	 * after receiving some data and then enabled the LPSPI again without performing
	 * a software reset.
	 * Workaround: Clear SR[REF] flag after LPSPI module enabled
	 */
	if ((base->SR & LPSPI_SR_REF_MASK) != 0U) {
		base->SR = LPSPI_SR_REF_MASK;
	}
#endif /* FSL_FEATURE_LPSPI_HAS_ERRATA_051472 */
}

/*
 * Avoid register reading problems: Reading the Transmit Command Register will return
 * the current state of the command register. Reading the Transmit Command Register at the
 * same time that the Transmit Command Register is loaded from the transmit FIFO, can
 * return an incorrect Transmit Command Register value. It is recommended:
 * - to either read the Transmit Command Register when the transmit FIFO is empty,
 * - or to read the Transmit Command Register more than once and then compare the
 *   returned values.
 */
static inline uint32_t lpspi_read_tcr(LPSPI_Type *base)
{
	uint32_t tcr_values[2];
	uint32_t i = 0u;

	tcr_values[0] = base->TCR;
	do {
		i = (i + 1u) % 2u;
		/* ERR050606 LPSPI: TCR value does not get resampled when polling the
		 * register.
		 * Workaround: After reading the Transmit Command Register must always
		 * access a different register in between subsequent reads from TCR.
		 */
		(void)base->SR;
		tcr_values[i] = base->TCR;
	} while (tcr_values[0] != tcr_values[1]);

	return tcr_values[0];
}

/* Common helper functions used to interact with LPSPI FIFOs (TX and RX) when dealing
 * with cpu-based implementation.
 */
static inline uint8_t rx_fifo_cur_len(LPSPI_Type *base)
{
	return (base->FSR & LPSPI_FSR_RXCOUNT_MASK) >> LPSPI_FSR_RXCOUNT_SHIFT;
}

static inline uint8_t tx_fifo_cur_len(LPSPI_Type *base)
{
	return (base->FSR & LPSPI_FSR_TXCOUNT_MASK) >> LPSPI_FSR_TXCOUNT_SHIFT;
}

/* Verifies spi_cfg validity and set up configuration of hardware for xfer
 * Unsets interrupt and watermark options, specific implementation should configure that.
 * Sets bits in the TCR ONLY *directly* relating to what is in the spi_config struct.
 */
int lpspi_configure(const struct device *dev, const struct spi_config *spi_cfg);

int spi_nxp_init_common(const struct device *dev);

/* common api function for now */
int spi_lpspi_release(const struct device *dev, const struct spi_config *spi_cfg);

int lpspi_wait_tx_fifo_empty(const struct device *dev);

#ifdef CONFIG_PM_DEVICE_RUNTIME
int lpspi_runtime_get(const struct device *dev);
void lpspi_runtime_put(const struct device *dev);
#else
static inline int lpspi_runtime_get(const struct device *dev)
{
	ARG_UNUSED(dev);
	return 0;
}

static inline void lpspi_runtime_put(const struct device *dev)
{
	ARG_UNUSED(dev);
}
#endif

#ifdef CONFIG_PM_DEVICE
int lpspi_pm_action(const struct device *dev, enum pm_device_action action);
int lpspi_pm_start(const struct device *dev);
void lpspi_pm_finish(const struct device *dev);
void lpspi_pm_abort(const struct device *dev);
bool lpspi_pm_active(const struct device *dev);
int lpspi_assert_cs(const struct device *dev, const struct spi_config *owner);
#else
static inline int lpspi_pm_start(const struct device *dev)
{
	ARG_UNUSED(dev);
	return 0;
}

static inline void lpspi_pm_finish(const struct device *dev)
{
	ARG_UNUSED(dev);
}

static inline void lpspi_pm_abort(const struct device *dev)
{
	ARG_UNUSED(dev);
}

static inline bool lpspi_pm_active(const struct device *dev)
{
	ARG_UNUSED(dev);
	return true;
}

static inline int lpspi_assert_cs(const struct device *dev, const struct spi_config *owner)
{
	struct lpspi_data *data = dev->data;

	ARG_UNUSED(owner);
	ARG_UNUSED(data);
	spi_context_cs_control(&data->ctx, true);
	return 0;
}
#endif

static inline bool lpspi_is_idle(LPSPI_Type *base)
{
	return tx_fifo_cur_len(base) == 0 && !(base->SR & LPSPI_SR_MBF_MASK);
}

static inline bool lpspi_pm_finish_pending(const struct device *dev)
{
#ifdef CONFIG_PM_DEVICE
	const struct lpspi_data *data = dev->data;

	return data->pm.finishing;
#else
	ARG_UNUSED(dev);
	return false;
#endif
}

static inline bool lpspi_pm_defer_finish(const struct device *dev, LPSPI_Type *base)
{
#ifdef CONFIG_PM_DEVICE
	struct lpspi_data *data = dev->data;

	if (data->pm.held_config == NULL && !lpspi_is_idle(base)) {
		/* The final PCS command can still be in the FIFO when the data is done. */
		data->pm.finishing = true;
		base->FCR &= ~LPSPI_FCR_TXWATER_MASK;
		base->IER = LPSPI_IER_TCIE_MASK | LPSPI_IER_TDIE_MASK;
		return true;
	}
#else
	ARG_UNUSED(dev);
	ARG_UNUSED(base);
#endif
	return false;
}

static inline bool lpspi_pm_finish_ready(LPSPI_Type *base)
{
	if (!lpspi_is_idle(base)) {
		/* Do not leave a stale completion flag or an empty FIFO interrupt armed. */
		base->SR = LPSPI_SR_TCF_MASK;
		if (tx_fifo_cur_len(base) == 0) {
			base->IER = LPSPI_IER_TCIE_MASK;
		}
		if (!lpspi_is_idle(base)) {
			return false;
		}
	}
	base->IER = 0;
	return true;
}

#if defined(CONFIG_SPI_NXP_LPSPI_DMA) || defined(CONFIG_SPI_NXP_LPSPI_RTIO_DMA)
void lpspi_pm_stop_dma(const struct device *dev, const struct device *tx_dev, uint32_t tx_channel,
		       const struct device *rx_dev, uint32_t rx_channel);
#endif

#define SPI_LPSPI_IRQ_FUNC_LP_FLEXCOMM(n)                                                     \
	nxp_lp_flexcomm_setirqhandler(DEVICE_DT_GET(DT_INST_PARENT(n)), DEVICE_DT_INST_GET(n),     \
				      LP_FLEXCOMM_PERIPH_LPSPI, lpspi_isr);

#define SPI_LPSPI_IRQ_FUNC_DISTINCT(n)                                                        \
	IRQ_CONNECT(DT_INST_IRQN(n), DT_INST_IRQ(n, priority), lpspi_isr, DEVICE_DT_INST_GET(n),   \
		    0);                                                                            \
	irq_enable(DT_INST_IRQN(n));

#define SPI_LPSPI_IRQ_FUNC(n) COND_CODE_1(DT_NODE_HAS_COMPAT(DT_INST_PARENT(n),                    \
								  nxp_lp_flexcomm),                \
						(SPI_LPSPI_IRQ_FUNC_LP_FLEXCOMM(n)),               \
						(SPI_LPSPI_IRQ_FUNC_DISTINCT(n)))

#define LPSPI_IRQN(n) COND_CODE_1(DT_NODE_HAS_COMPAT(DT_INST_PARENT(n), nxp_lp_flexcomm),	   \
					(DT_IRQN(DT_INST_PARENT(n))), (DT_INST_IRQN(n)))

#define SPI_LPSPI_CONFIG_INIT(n, init_as_controller)                                          \
	static const struct lpspi_config lpspi_config_##n = {                                \
		DEVICE_MMIO_NAMED_ROM_INIT(reg_base, DT_DRV_INST(n)),                              \
		.clock_dev = DEVICE_DT_GET(DT_INST_CLOCKS_CTLR(n)),                                \
		.clock_subsys = (clock_control_subsys_t)DT_INST_CLOCKS_CELL(n, name),              \
		.clock_cfg = (clock_control_subsys_t)COND_CODE_1(                                  \
			DT_INST_CLOCKS_HAS_NAME(n, source),                                        \
			(DT_INST_CLOCKS_CELL_BY_NAME(n, source, name)), (0U)),                     \
		.irq_config_func = lpspi_config_func_##n,                                          \
		.init_controller = init_as_controller,                                            \
		.pcs_sck_delay = DT_INST_PROP_OR(n, pcs_sck_delay, 0),                             \
		.sck_pcs_delay = DT_INST_PROP_OR(n, sck_pcs_delay, 0),                             \
		.transfer_delay = DT_INST_PROP_OR(n, transfer_delay, 0),                           \
		.pincfg = PINCTRL_DT_INST_DEV_CONFIG_GET(n),                                       \
		.reset = RESET_DT_SPEC_INST_GET_OR(n, {0}),                                        \
		.data_pin_config = (uint8_t)DT_INST_ENUM_IDX(n, data_pin_config),                  \
		.tristate_output = DT_INST_PROP(n, tristate_output),                               \
		.rx_fifo_size = (uint8_t)DT_INST_PROP(n, rx_fifo_size),                            \
		.tx_fifo_size = (uint8_t)DT_INST_PROP(n, tx_fifo_size),                            \
		.irqn = (uint8_t)LPSPI_IRQN(n),                                                    \
	};

#define SPI_NXP_LPSPI_COMMON_INIT(n)                                                               \
	PINCTRL_DT_INST_DEFINE(n);                                                                 \
	PM_DEVICE_DT_INST_DEFINE(n, lpspi_pm_action);                                              \
                                                                                                   \
	static void lpspi_config_func_##n(const struct device *dev)                                \
	{                                                                                          \
		SPI_LPSPI_IRQ_FUNC(n)                                                         \
	}

#define SPI_NXP_LPSPI_COMMON_DATA_INIT(n)                                                          \
	SPI_CONTEXT_INIT_LOCK(lpspi_data_##n, ctx),                                             \
		SPI_CONTEXT_INIT_SYNC(lpspi_data_##n, ctx),                                     \
		SPI_CONTEXT_CS_GPIOS_INITIALIZE(DT_DRV_INST(n), ctx)

#define SPI_NXP_LPSPI_HAS_DMAS(n)                                                                  \
	UTIL_AND(DT_INST_DMAS_HAS_NAME(n, tx), DT_INST_DMAS_HAS_NAME(n, rx))

#endif /* ZEPHYR_DRIVERS_SPI_SPI_NXP_LPSPI_PRIV_H_ */
