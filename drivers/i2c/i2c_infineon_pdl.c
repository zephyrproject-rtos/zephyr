/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Infineon Technologies AG,
 * SPDX-FileCopyrightText: or an affiliate of Infineon Technologies AG. All rights reserved.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @brief I2C driver for the Infineon SCB, built on the PDL.
 */

#define DT_DRV_COMPAT infineon_scb_i2c

/*
 * Compatibles served by this driver, for DEVICE_DT_ASSUME_ANY(). DT_DRV_COMPAT
 * is defined with the literal compatible rather than these names, as tools
 * that scan driver sources look for the literal value.
 */
#define IFX_I2C_COMPAT      infineon_scb_i2c
#define IFX_I2C_FLAT_COMPAT infineon_i2c

#include <infineon_kconfig.h>

#include <zephyr/drivers/i2c.h>
#include <zephyr/drivers/pinctrl.h>
#include <zephyr/drivers/clock_control/clock_control_ifx_cat1.h>
#include <zephyr/drivers/clock_control/clock_control_ifx.h>
#include <zephyr/drivers/clock_control.h>
#include <zephyr/dt-bindings/clock/ifx_clock_source_common.h>
#include <zephyr/pm/device.h>
#include <zephyr/pm/device_runtime.h>
#include <zephyr/pm/pm.h>
#include <zephyr/pm/policy.h>
#include <zephyr/sys/__assert.h>

#include <zephyr/logging/log.h>
#include <infineon_scb.h>
LOG_MODULE_REGISTER(i2c_infineon, CONFIG_I2C_LOG_LEVEL);

#include "cy_scb_i2c.h"

#include "i2c-priv.h"

#ifdef CONFIG_I2C_INFINEON_BUS_RECOVERY
#include "i2c_bitbang.h"
#include <zephyr/drivers/gpio.h>
#endif /* CONFIG_I2C_INFINEON_BUS_RECOVERY */

#define I2C_INFINEON_EVENTS_MASK                                                                   \
	(CY_SCB_I2C_MASTER_WR_CMPLT_EVENT | CY_SCB_I2C_MASTER_RD_CMPLT_EVENT |                     \
	 CY_SCB_I2C_MASTER_ERR_EVENT)

#define I2C_INFINEON_TARGET_EVENTS_MASK                                                            \
	(CY_SCB_I2C_SLAVE_READ_EVENT | CY_SCB_I2C_SLAVE_WRITE_EVENT |                              \
	 CY_SCB_I2C_SLAVE_RD_BUF_EMPTY_EVENT | CY_SCB_I2C_SLAVE_RD_CMPLT_EVENT |                   \
	 CY_SCB_I2C_SLAVE_WR_CMPLT_EVENT | CY_SCB_I2C_SLAVE_RD_BUF_EMPTY_EVENT |                   \
	 CY_SCB_I2C_SLAVE_ERR_EVENT)

/* States for ASYNC operations */
#define I2C_INFINEON_PENDING_NONE  (0)
#define I2C_INFINEON_PENDING_RX    (1)
#define I2C_INFINEON_PENDING_TX    (2)
#define I2C_INFINEON_PENDING_TX_RX (3)

/* I2C speed */
#define I2C_INFINEON_SPEED_STANDARD_HZ  (100000UL)
#define I2C_INFINEON_SPEED_FAST_HZ      (400000UL)
#define I2C_INFINEON_SPEED_FAST_PLUS_HZ (1000000UL)

/* Bound on waiting for the controller to go idle after an abort */
#define I2C_INFINEON_IDLE_TIMEOUT_US 10000U

/* Data structure */
struct i2c_infineon_event_callback_data {
	cy_israddress callback;
	void *callback_arg;
};

struct i2c_infineon_data {
	cy_stc_scb_i2c_context_t context;
	cy_stc_scb_i2c_config_t scb_config;
	uint16_t pending;
	uint32_t irq_cause;
	cy_stc_scb_i2c_master_xfer_config_t rx_config;
	cy_stc_scb_i2c_master_xfer_config_t tx_config;
	struct i2c_infineon_event_callback_data callback_data;
	struct k_sem operation_sem;
	struct k_sem transfer_sem;
	bool error;
	bool rx_overrun;
#if !defined(CONFIG_CLOCK_CONTROL_IFX_PERI_CLOCK_V2)
	struct ifx_cat1_clock clock;
#endif
	struct i2c_target_config *p_target_config;
	uint32_t controller_config;
	uint8_t i2c_target_wr_byte;
	uint8_t target_wr_buffer[CONFIG_I2C_INFINEON_CAT1_TARGET_BUF];
	uint8_t target_address;
	uint32_t frequencyhal_hz;
	cy_stc_syspm_callback_t i2c_deep_sleep;
	cy_stc_syspm_callback_params_t i2c_deep_sleep_param;
};

/* Device config structure */
struct i2c_infineon_config {
	uint32_t controller_frequency;
	CySCB_Type *base;
	const struct pinctrl_dev_config *pcfg;
	uint8_t irq_priority;
	uint32_t irq_num;
	en_clk_dst_t clk_dst;
#if defined(CONFIG_CLOCK_CONTROL_IFX_PERI_CLOCK_V2)
	const struct device *clk_dev;
	struct ifx_clk_peri clk_info;
#endif
	void (*irq_config_func)(const struct device *dev);
	cy_cb_scb_i2c_handle_events_t i2c_handle_events_func;
	k_timeout_t transfer_timeout;
	bool controller_rx_fifo;
#ifdef CONFIG_I2C_INFINEON_BUS_RECOVERY
	struct gpio_dt_spec scl;
	struct gpio_dt_spec sda;
#endif /* CONFIG_I2C_INFINEON_BUS_RECOVERY */
};

/*
 * The PSoC 4 PDL variant of Cy_SCB_I2C_Enable() takes the context pointer while
 * every other family takes only the base. Wrap the difference in one place.
 */
static inline void i2c_infineon_enable(const struct i2c_infineon_config *config,
				       struct i2c_infineon_data *data)
{
#if defined(CONFIG_SOC_FAMILY_INFINEON_PSOC4)
	Cy_SCB_I2C_Enable(config->base, &data->context);
#else
	ARG_UNUSED(data);
	Cy_SCB_I2C_Enable(config->base);
#endif
}

/* Default SCB/I2C configuration template (read-only). Each device instance
 * keeps its own mutable copy in struct i2c_infineon_data::scb_config so that
 * concurrent I2C instances cannot corrupt each other's configuration.
 */
static const cy_stc_scb_i2c_config_t i2c_infineon_default_config = {
	.i2cMode = CY_SCB_I2C_MASTER,
	.useRxFifo = false,
	.useTxFifo = true,
	.slaveAddress = 0,
	.slaveAddressMask = 0,
	.acceptAddrInFifo = false,
	.ackGeneralAddr = false,
	.enableWakeFromSleep = false,
	.enableDigitalFilter = false,
	.lowPhaseDutyCycle = 8,
	.highPhaseDutyCycle = 8,
};

typedef void (*i2c_infineon_event_callback_t)(void *callback_arg, uint32_t event);

/**
 * @brief Ask the controller to abort the transfer in progress.
 *
 * Returns without waiting for the STOP, so it is safe from the interrupt
 * handler.  The PDL clears CY_SCB_I2C_MASTER_BUSY from the SCB interrupt once
 * the STOP completes; wait for that from thread context with
 * i2c_infineon_wait_controller_idle().  Does nothing when no transfer is
 * running.
 *
 * @param[in] dev I2C device instance.
 */
static void i2c_infineon_abort_request(const struct device *dev)
{
	struct i2c_infineon_data *data = dev->data;
	const struct i2c_infineon_config *const config = dev->config;

	if (data->pending == I2C_INFINEON_PENDING_NONE) {
		return;
	}

	if (data->pending == I2C_INFINEON_PENDING_RX) {
		Cy_SCB_I2C_MasterAbortRead(config->base, &data->context);
	} else {
		Cy_SCB_I2C_MasterAbortWrite(config->base, &data->context);
	}
}

/**
 * @brief Wait for the controller to go idle, up to I2C_INFINEON_IDLE_TIMEOUT_US.
 *
 * Thread context only.  CY_SCB_I2C_MASTER_BUSY is cleared by the SCB
 * interrupt, so a wait inside that interrupt always runs to the timeout.
 *
 * @param[in] dev I2C device instance.
 *
 * @retval 0 The controller is idle.
 * @retval -ETIMEDOUT The controller was still busy at the timeout.
 */
static int i2c_infineon_wait_controller_idle(const struct device *dev)
{
	struct i2c_infineon_data *data = dev->data;

	if (!WAIT_FOR((data->context.masterStatus & CY_SCB_I2C_MASTER_BUSY) == 0U,
		      I2C_INFINEON_IDLE_TIMEOUT_US, k_busy_wait(1U))) {
		return -ETIMEDOUT;
	}

	return 0;
}

static void i2c_infineon_handle_target_read_event(const struct device *dev)
{
	struct i2c_infineon_data *data = dev->data;
	const struct i2c_infineon_config *const config = dev->config;

	/* Repeated-start: flush pending write data before switching to read,
	 * since WR_CMPLT_EVENT won't fire without a STOP.
	 */
	if (data->context.state == CY_SCB_I2C_SLAVE_RX) {
		if (data->p_target_config->callbacks->write_received) {
			for (int i = 0; i < (int)data->context.slaveRxBufferIdx; i++) {
				data->p_target_config->callbacks->write_received(
					data->p_target_config, data->target_wr_buffer[i]);
			}
		}
		if (data->p_target_config->callbacks->stop) {
			data->p_target_config->callbacks->stop(data->p_target_config);
		}
	}

	if (data->p_target_config->callbacks->read_requested) {
		data->p_target_config->callbacks->read_requested(data->p_target_config,
								 &data->i2c_target_wr_byte);
		Cy_SCB_I2C_SlaveConfigReadBuf(config->base, &data->i2c_target_wr_byte, 1,
					      &data->context);
	}
}

static void i2c_infineon_handle_target_events(const struct device *dev, uint32_t event)
{
	struct i2c_infineon_data *data = dev->data;
	const struct i2c_infineon_config *const config = dev->config;

	if (0 != (CY_SCB_I2C_SLAVE_READ_EVENT & event)) {
		i2c_infineon_handle_target_read_event(dev);
	}

	if (0 != (CY_SCB_I2C_SLAVE_RD_BUF_EMPTY_EVENT & event)) {
		if (data->p_target_config->callbacks->read_processed) {
			data->p_target_config->callbacks->read_processed(data->p_target_config,
									 &data->i2c_target_wr_byte);
			Cy_SCB_I2C_SlaveConfigReadBuf(config->base, &data->i2c_target_wr_byte, 1,
						      &data->context);
		}
	}

	if (0 != (CY_SCB_I2C_SLAVE_WRITE_EVENT & event)) {
		Cy_SCB_I2C_SlaveConfigWriteBuf(config->base, (uint8_t *)data->target_wr_buffer,
					       CONFIG_I2C_INFINEON_CAT1_TARGET_BUF, &data->context);
		if (data->p_target_config->callbacks->write_requested) {
			data->p_target_config->callbacks->write_requested(data->p_target_config);
		}
	}

	if (0 != (CY_SCB_I2C_SLAVE_WR_CMPLT_EVENT & event)) {
		if (data->p_target_config->callbacks->write_received) {
			for (int i = 0; i < data->context.slaveRxBufferIdx; i++) {
				data->p_target_config->callbacks->write_received(
					data->p_target_config, data->target_wr_buffer[i]);
			}
		}
		if (data->p_target_config->callbacks->stop) {
			data->p_target_config->callbacks->stop(data->p_target_config);
		}
	}

	if (0 != (CY_SCB_I2C_SLAVE_RD_CMPLT_EVENT & event)) {
		if (data->p_target_config->callbacks->stop) {
			data->p_target_config->callbacks->stop(data->p_target_config);
		}
	}
}

static void i2c_infineon_event_handler(void *callback_arg, uint32_t event)
{
	const struct device *dev = (const struct device *)callback_arg;
	struct i2c_infineon_data *data = dev->data;
	const struct i2c_infineon_config *const config = dev->config;

	if (((CY_SCB_I2C_MASTER_ERR_EVENT | CY_SCB_I2C_SLAVE_ERR_EVENT) & event) != 0) {
		/*
		 * Waiting here for the STOP would spin for the full timeout:
		 * the status that reports it is cleared by this interrupt.
		 * Request the abort only; the transfer thread waits for the
		 * controller to go idle.  Clearing the async state now stops
		 * the interrupt handler from starting a spurious read after a
		 * failed write.
		 */
		i2c_infineon_abort_request(dev);
		data->pending = I2C_INFINEON_PENDING_NONE;
		data->error = true;
		k_sem_give(&data->transfer_sem);
	} else if ((data->pending == I2C_INFINEON_PENDING_TX_RX) &&
		   ((CY_SCB_I2C_MASTER_WR_CMPLT_EVENT & event) != 0)) {
		/*
		 * Chain the read phase only after the write phase completes. A
		 * write to an absent target reports its address NACK through the
		 * error event above, so the read is never issued and cannot
		 * return stale data.
		 */
		data->pending = I2C_INFINEON_PENDING_RX;
		Cy_SCB_I2C_MasterRead(config->base, &data->rx_config, &data->context);
	} else if (((data->pending == I2C_INFINEON_PENDING_TX) &&
		    ((CY_SCB_I2C_MASTER_WR_CMPLT_EVENT & event) != 0)) ||
		   ((data->pending == I2C_INFINEON_PENDING_RX) &&
		    ((CY_SCB_I2C_MASTER_RD_CMPLT_EVENT & event) != 0))) {
		/*
		 * With a target registered, this handler also receives target
		 * events, which say nothing about the controller transfer.
		 * Ending the transfer on one of them, or on any event other than
		 * the completion of the phase in progress, would return to the
		 * caller before its transfer completes.
		 *
		 * When the transfer does end, clear the state before giving
		 * transfer_sem: the caller can start its next transfer as soon
		 * as this interrupt handler returns, and that transfer requires
		 * an idle controller.
		 */
		data->pending = I2C_INFINEON_PENDING_NONE;
		k_sem_give(&data->transfer_sem);
	} else {
		/* Not a terminal event for the phase in progress. */
	}

	if (data->p_target_config != NULL) {
		i2c_infineon_handle_target_events(dev, event);
	}
}

/**
 * @brief Arm a registered target's receive buffer and events.
 *
 * A target acknowledges a write only while its receive buffer is armed, and
 * its events reach the handler only while they are set in irq_cause.  Call
 * this after anything that resets the SCB or its PDL context.  Does nothing
 * when no target is registered.
 *
 * @param[in] dev I2C device instance.
 */
static void i2c_infineon_target_arm(const struct device *dev)
{
	struct i2c_infineon_data *data = dev->data;
	const struct i2c_infineon_config *const config = dev->config;

	if (data->p_target_config == NULL) {
		return;
	}

	Cy_SCB_I2C_SlaveConfigWriteBuf(config->base, (uint8_t *)data->target_wr_buffer,
				       CONFIG_I2C_INFINEON_CAT1_TARGET_BUF, &data->context);
	data->irq_cause |= I2C_INFINEON_TARGET_EVENTS_MASK;
}

static void i2c_infineon_register_callback(const struct device *dev,
					   i2c_infineon_event_callback_t callback,
					   void *callback_arg)
{

	struct i2c_infineon_data *const data = dev->data;
	const struct i2c_infineon_config *const config = dev->config;

	data->callback_data.callback = (cy_israddress)callback;
	data->callback_data.callback_arg = callback_arg;

	Cy_SCB_I2C_RegisterEventCallback(config->base, config->i2c_handle_events_func,
					 &(data->context));

	data->irq_cause = 0;
}

/*
 * Configure the SCB oversampling-clock (peripheral clock) divider for a given
 * I2C data rate.
 *
 * Assumes freq is a valid, non-zero I2C data rate as validated by the caller
 * (i2c_infineon_configure).
 *
 * The SCB derives SCL from an oversampling clock (clk_scb) that must fall inside
 * a speed- and mode-dependent frequency window (the CY_SCB_I2C_MASTER/SLAVE_*
 * _CLK_MIN/MAX ranges in cy_scb_i2c.h). This routine selects a clk_scb target
 * inside that window, programs the peripheral divider to approximate it from the
 * source clock, then lets Cy_SCB_I2C_SetDataRate() derive the SCL low/high
 * phases. Values assume analog-filter configuration (enableDigitalFilter=false).
 *
 * Selected clk_scb targets:
 *
 * Controller mode:
 *   100 kHz:  [1.55, 3.2] MHz    (selected: 2 MHz)
 *   400 kHz:  [7.82, 10] MHz     (selected: 8 MHz)
 *   1 MHz:    [14.32, 25.8] MHz  (selected: 24 MHz)
 *
 * Target mode:
 *   100 kHz:  [1.55, 12.8] MHz   (selected: 8 MHz)
 *   400 kHz:  [7.82, 15.38] MHz  (selected: 12 MHz)
 *   1 MHz:    [15.84, 89.0] MHz  (selected: 24 MHz)
 *
 * Returns 0 on success, negative errno otherwise.
 */
#if defined(CONFIG_CLOCK_CONTROL_IFX_PERI_CLOCK_V2)
static int i2c_infineon_set_peri_divider(const struct device *dev, uint32_t freq,
					 bool is_target_mode)
{
/* Controller mode oversampling clock frequencies */
#define I2C_INFINEON_PERI_CLOCK_CTRL_STD  2000000UL
#define I2C_INFINEON_PERI_CLOCK_CTRL_FST  8000000UL
#define I2C_INFINEON_PERI_CLOCK_CTRL_FSTP 24000000UL

/* Target mode oversampling clock frequencies */
#define I2C_INFINEON_PERI_CLOCK_TGT_STD  8000000UL
#define I2C_INFINEON_PERI_CLOCK_TGT_FST  12000000UL
#define I2C_INFINEON_PERI_CLOCK_TGT_FSTP 24000000UL

	const struct i2c_infineon_config *const config = dev->config;
	CySCB_Type *base = config->base;
	uint32_t peri_freq = 0;
	uint32_t data_rate;
	int ret;

	/* Map I2C data rate to the required SCB oversampling clock frequency */
	if (freq == 0) {
		return -EINVAL;
	} else if (freq <= CY_SCB_I2C_STD_DATA_RATE) {
		peri_freq = is_target_mode ? I2C_INFINEON_PERI_CLOCK_TGT_STD
					   : I2C_INFINEON_PERI_CLOCK_CTRL_STD;
	} else if (freq <= CY_SCB_I2C_FST_DATA_RATE) {
		peri_freq = is_target_mode ? I2C_INFINEON_PERI_CLOCK_TGT_FST
					   : I2C_INFINEON_PERI_CLOCK_CTRL_FST;
	} else if (freq <= CY_SCB_I2C_FSTP_DATA_RATE) {
		peri_freq = is_target_mode ? I2C_INFINEON_PERI_CLOCK_TGT_FSTP
					   : I2C_INFINEON_PERI_CLOCK_CTRL_FSTP;
	} else {
		return -EINVAL;
	}

	ret = clock_control_set_rate(config->clk_dev,
				     (clock_control_subsys_t)&config->clk_info, &peri_freq);
	if (ret < 0) {
		return ret;
	}

	ret = clock_control_get_rate(config->clk_dev,
				     (clock_control_subsys_t)&config->clk_info, &peri_freq);
	if (ret < 0) {
		return ret;
	}

	/* SetDataRate returns the achieved SCL rate, or 0 if none is valid. */
	data_rate = Cy_SCB_I2C_SetDataRate(base, freq, peri_freq);
	if (data_rate == 0U) {
		LOG_ERR("Failed to derive a valid I2C data rate from clk_scb %u Hz",
			(unsigned int)peri_freq);
		return -EIO;
	}

	return 0;
}
#else
static int i2c_infineon_set_peri_divider(const struct device *dev, uint32_t freq,
					 bool is_target_mode)
{
/* Controller mode oversampling clock frequencies */
#define I2C_INFINEON_PERI_CLOCK_CTRL_STD  2000000UL
#define I2C_INFINEON_PERI_CLOCK_CTRL_FST  8000000UL
#define I2C_INFINEON_PERI_CLOCK_CTRL_FSTP 24000000UL

/* Target mode oversampling clock frequencies */
#define I2C_INFINEON_PERI_CLOCK_TGT_STD  8000000UL
#define I2C_INFINEON_PERI_CLOCK_TGT_FST  12000000UL
#define I2C_INFINEON_PERI_CLOCK_TGT_FSTP 24000000UL

	struct i2c_infineon_data *data = dev->data;
	const struct i2c_infineon_config *const config = dev->config;
	CySCB_Type *base = config->base;
	uint32_t peri_freq = 0;
	uint32_t source_freq;
	uint32_t div_value;
	uint32_t actual_peri_freq;
	uint32_t data_rate;
	cy_rslt_t status;
	const bool clk_is_fractional = ifx_cat1_utils_peri_is_fract_div(&data->clock);

	/* Map I2C data rate to the required SCB oversampling clock frequency */
	if (freq == 0) {
		return -EINVAL;
	} else if (freq <= CY_SCB_I2C_STD_DATA_RATE) {
		peri_freq = is_target_mode ? I2C_INFINEON_PERI_CLOCK_TGT_STD
					   : I2C_INFINEON_PERI_CLOCK_CTRL_STD;
	} else if (freq <= CY_SCB_I2C_FST_DATA_RATE) {
		peri_freq = is_target_mode ? I2C_INFINEON_PERI_CLOCK_TGT_FST
					   : I2C_INFINEON_PERI_CLOCK_CTRL_FST;
	} else if (freq <= CY_SCB_I2C_FSTP_DATA_RATE) {
		peri_freq = is_target_mode ? I2C_INFINEON_PERI_CLOCK_TGT_FSTP
					   : I2C_INFINEON_PERI_CLOCK_CTRL_FSTP;
	} else {
		return -EINVAL;
	}

	/* Determine the clock feeding the peripheral divider. */
#if defined(CONFIG_SOC_FAMILY_INFINEON_PSOC4)
	/* PSoC4 sources all peripheral dividers directly from HFCLK. */
	source_freq = Cy_SysClk_ClkHfGetFrequency();
#else
	/*
	 * Reconstruct the pre-divider source frequency from the current divider
	 * setting: source = current_output * current_ratio. This invariant holds
	 * regardless of the divider's current value, so it is robust across
	 * repeated reconfigurations and independent of the SoC-specific
	 * HFCLK-to-peripheral-group routing.
	 */
	if (clk_is_fractional) {
		uint32_t div_int = 0;
		uint32_t div_frac = 0;

		ifx_cat1_utils_peri_pclk_get_frac_divider(config->clk_dst, &data->clock, &div_int,
							  &div_frac);
		/* Fractional dividers step in 1/32; ratio = (div_int + 1) + div_frac/32. */
		source_freq = (uint32_t)(((uint64_t)ifx_cat1_utils_peri_pclk_get_frequency(
						  config->clk_dst, &data->clock) *
					  (((div_int + 1) * 32U) + div_frac)) /
					 32U);
	} else {
		source_freq =
			ifx_cat1_utils_peri_pclk_get_frequency(config->clk_dst, &data->clock) *
			(ifx_cat1_utils_peri_pclk_get_divider(config->clk_dst, &data->clock) + 1);
	}
#endif

	if (source_freq == 0) {
		return -EINVAL;
	}

	/*
	 * Truncate (floor) so the resulting clk_scb is >= the selected target,
	 * keeping it inside the SCB's valid window even after integer rounding.
	 */
	div_value = source_freq / peri_freq;
	if (div_value == 0) {
		div_value = 1;
	}

	/*
	 * The divider is already running (it feeds the SCB), so the DIV_CMD
	 * register requires the disable -> set -> enable sequence when changing
	 * its value; writing the new value while it is still enabled is not the
	 * sanctioned procedure.
	 */
	status = ifx_cat1_utils_peri_pclk_disable_divider(config->clk_dst, &data->clock);
	if (status != CY_SYSCLK_SUCCESS) {
		LOG_ERR("Failed to disable I2C peripheral clock divider (status=0x%x)",
			(unsigned int)status);
		return -EIO;
	}

	/* Program the divider (integer or fractional depending on divider type). */
	if (clk_is_fractional) {
		/*
		 * Integer-only ratio: div_value was floored above and the target
		 * clk_scb sits well inside the SCB oversampling window, so the
		 * fractional part is intentionally forced to 0.
		 */
		status = ifx_cat1_utils_peri_pclk_set_frac_divider(config->clk_dst, &data->clock,
							   div_value - 1, 0);
	} else {
		status = ifx_cat1_utils_peri_pclk_set_divider(config->clk_dst, &data->clock,
						      div_value - 1);
	}

	if (status != CY_SYSCLK_SUCCESS) {
		LOG_ERR("Failed to set I2C peripheral clock divider (status=0x%x)",
			(unsigned int)status);
		return -EIO;
	}

	/* Re-enable the divider so the SCB oversampling clock resumes running. */
	status = ifx_cat1_utils_peri_pclk_enable_divider(config->clk_dst, &data->clock);
	if (status != CY_SYSCLK_SUCCESS) {
		LOG_ERR("Failed to enable I2C peripheral clock divider (status=0x%x)",
			(unsigned int)status);
		return -EIO;
	}

	actual_peri_freq = ifx_cat1_utils_peri_pclk_get_frequency(config->clk_dst, &data->clock);

	/* SetDataRate returns the achieved SCL rate, or 0 if none is valid. */
	data_rate = Cy_SCB_I2C_SetDataRate(base, freq, actual_peri_freq);
	if (data_rate == 0U) {
		LOG_ERR("Failed to derive a valid I2C data rate from clk_scb %u Hz",
			(unsigned int)actual_peri_freq);
		return -EIO;
	}

	return 0;
}
#endif

/**
 * @brief Apply a bus configuration and re-initialise the SCB.
 *
 * Also selects the receive path for the role being configured, since the RX
 * FIFO suits a controller but changes when a target refuses further bytes.
 *
 * @param[in] dev I2C device instance.
 * @param[in] dev_config Speed and role bits, or zero to re-apply the role and
 *                       speed already held.
 *
 * @retval 0 Configured and enabled.
 * @retval -ERANGE The requested speed is outside the supported set.
 * @retval -EIO Ten-bit addressing was requested, or the SCB or its clock
 *              divider did not initialise.
 */
static int i2c_infineon_configure(const struct device *dev, uint32_t dev_config)
{
	DEVICE_DT_ASSUME_ANY(dev, IFX_I2C_COMPAT, IFX_I2C_FLAT_COMPAT);

	struct i2c_infineon_data *data = dev->data;
	const struct i2c_infineon_config *config = dev->config;
	cy_en_scb_i2c_status_t rslt;
	int ret;
	bool is_target_mode = false;

	if (dev_config != 0) {
		switch (I2C_SPEED_GET(dev_config)) {
		case I2C_SPEED_STANDARD:
			data->frequencyhal_hz = I2C_INFINEON_SPEED_STANDARD_HZ;
			break;
		case I2C_SPEED_FAST:
			data->frequencyhal_hz = I2C_INFINEON_SPEED_FAST_HZ;
			break;
		case I2C_SPEED_FAST_PLUS:
			data->frequencyhal_hz = I2C_INFINEON_SPEED_FAST_PLUS_HZ;
			break;
		default:
			LOG_ERR("Unsupported speed");
			return -ERANGE;
		}

		/* This is deprecated and could be ignored in the future */
		if (dev_config & I2C_ADDR_10_BITS) {
			LOG_ERR("10-bit addressing mode is not supported");
			return -EIO;
		}

		if (dev_config & I2C_MODE_CONTROLLER) {
			data->scb_config.i2cMode = CY_SCB_I2C_MASTER;
			is_target_mode = false;
		} else {
			data->scb_config.i2cMode = CY_SCB_I2C_SLAVE;
			is_target_mode = true;
		}
	} else {
		is_target_mode = (data->scb_config.i2cMode == CY_SCB_I2C_SLAVE);
	}

	/* Acquire semaphore (block I2C operation for another thread) */
	ret = k_sem_take(&data->operation_sem, K_FOREVER);
	if (ret < 0) {
		return -EIO;
	}

	data->scb_config.slaveAddress = data->target_address;

	if (is_target_mode) {
		data->scb_config.slaveAddressMask = 0xFE;
		data->scb_config.ackGeneralAddr = false;

		/* A target using the RX FIFO NACKs the controller only once the
		 * FIFO fills, not once the driver buffer fills, so the receiver
		 * stays on the byte-at-a-time path in this role.
		 */
		data->scb_config.useRxFifo = false;
	} else {
		/* Controller mode: the PDL consults these target-only fields only in
		 * target mode, but scb_config is a persistent per-instance copy, so
		 * reset them to their defaults to avoid carrying stale target state
		 * across a target-to-controller reconfiguration.
		 */
		data->scb_config.slaveAddressMask = 0;
		data->scb_config.ackGeneralAddr = false;

		/* Hardware acknowledges received bytes, which cuts the interrupt
		 * count on long reads and releases the byte a held read leaves
		 * outstanding when a later message appends to it.  The cost is a
		 * deadline: the acknowledge must be cleared before a buffer's
		 * final byte, or the controller clocks bytes past the end.
		 * i2c_infineon_isr_handler() reports that rather than letting it pass.
		 *
		 * A bus whose interrupt latency cannot meet that deadline sets
		 * infineon,rx-fifo-disable.  Bytes are then received one at a time and
		 * a late handler stretches SCL instead of losing data.
		 */
		data->scb_config.useRxFifo = config->controller_rx_fifo;
	}

#ifdef CONFIG_PM_DEVICE
	/*
	 * Enable I2C address-match wakeup from DeepSleep when this instance is
	 * marked as a wakeup source (only DeepSleep-capable SCB instances such
	 * as SCB0 support this).  The vendor Cy_SCB_I2C_DeepSleepCallback then
	 * keeps the target alive across DeepSleep (externally-clocked address
	 * match) so an addressed transaction wakes the device instead of being
	 * NAKed.  The flag is inert for controller mode.
	 */
	data->scb_config.enableWakeFromSleep = pm_device_wakeup_is_enabled(dev);
#endif /* CONFIG_PM_DEVICE */

	/* De-initialize SCB before re-configuring (required when switching modes) */
	Cy_SCB_I2C_Disable(config->base, &data->context);
	Cy_SCB_I2C_DeInit(config->base);

	/* Configure the I2C resource */
	rslt = Cy_SCB_I2C_Init(config->base, &data->scb_config, &data->context);
	if (rslt != CY_SCB_I2C_SUCCESS) {
		LOG_ERR("I2C configure failed with err 0x%x", rslt);
		k_sem_give(&data->operation_sem);
		return -EIO;
	}

	/* Program the SCB oversampling clock divider for the requested speed */
	if (i2c_infineon_set_peri_divider(dev, data->frequencyhal_hz, is_target_mode) != 0) {
		LOG_ERR("Failed to configure I2C peripheral clock divider");
		k_sem_give(&data->operation_sem);
		return -EIO;
	}

	i2c_infineon_enable(config, data);
	irq_enable(config->irq_num);

	/* Register an I2C event callback handler - explicitly drop the const here
	 * to maintain backwards compatibility. This warning went unnoticed in past
	 * iterations, and the proper fix of propagating the const may generate
	 * build warnings for active users / old applications
	 */
	i2c_infineon_register_callback(dev, i2c_infineon_event_handler, (void *)(uintptr_t)dev);

	/*
	 * Register the vendor PDL DeepSleep callback so the SCB is preserved across
	 * DeepSleep. With device PM, only a DeepSleep wakeup source needs it (target-
	 * mode address-match wake, see above); pm_device_wakeup_is_enabled() is
	 * always false without CONFIG_PM_DEVICE. With system PM but no device PM,
	 * always register it.
	 */
	bool register_deep_sleep_cb = pm_device_wakeup_is_enabled(dev);

#if !defined(CONFIG_PM_DEVICE) && defined(CONFIG_PM)
	register_deep_sleep_cb = true;
#endif

	if (register_deep_sleep_cb) {
		data->i2c_deep_sleep_param.context = &data->context;
		Cy_SysPm_RegisterCallback(&data->i2c_deep_sleep);
	} else {
		/* Drop any stale registration when no longer a wakeup source. */
		Cy_SysPm_UnregisterCallback(&data->i2c_deep_sleep);
	}

	if (!is_target_mode && (dev_config != 0)) {
		/*
		 * Remembered so that unregistering a target can put the
		 * controller back exactly as it was, rather than at whatever
		 * speed registering the target happened to select.
		 */
		data->controller_config = dev_config;
	}

	/* Release semaphore */
	k_sem_give(&data->operation_sem);
	return 0;
}

static int i2c_infineon_get_config(const struct device *dev, uint32_t *dev_config)
{
	DEVICE_DT_ASSUME_ANY(dev, IFX_I2C_COMPAT, IFX_I2C_FLAT_COMPAT);

	struct i2c_infineon_data *data = dev->data;
	uint32_t config;

	switch (data->frequencyhal_hz) {
	case I2C_INFINEON_SPEED_STANDARD_HZ:
		config = I2C_SPEED_SET(I2C_SPEED_STANDARD);
		break;
	case I2C_INFINEON_SPEED_FAST_HZ:
		config = I2C_SPEED_SET(I2C_SPEED_FAST);
		break;
	case I2C_INFINEON_SPEED_FAST_PLUS_HZ:
		config = I2C_SPEED_SET(I2C_SPEED_FAST_PLUS);
		break;
	default:
		LOG_ERR("Unsupported speed");
		return -ERANGE;
	}

	/* Return current configuration */
	*dev_config = config | I2C_MODE_CONTROLLER;

	return 0;
}

static int i2c_infineon_msg_validate(struct i2c_msg *msg, uint8_t num_msgs)
{
	for (uint32_t i = 0; i < num_msgs; i++) {
		if ((I2C_MSG_ADDR_10_BITS & msg[i].flags) || (msg[i].buf == NULL)) {
			return -EINVAL;
		}
	}
	return 0;
}

/**
 * @brief Test whether msg[i + 1] continues the addressed write at msg[i].
 *
 * A write run ends at I2C_MSG_STOP, at a direction change, and at
 * I2C_MSG_RESTART.
 *
 * @param[in] msg Message array passed to the transfer.
 * @param[in] num_msgs Number of messages in @p msg.
 * @param[in] i Index of the message being submitted.
 *
 * @retval true The bus stays held and the next buffer appends without a
 *              repeated START.
 * @retval false The run ends at msg[i].
 */
static bool i2c_infineon_write_run_continues(struct i2c_msg *msg, uint8_t num_msgs, uint32_t i)
{
	if ((i + 1) >= num_msgs) {
		return false;
	}

	if ((msg[i].flags & I2C_MSG_STOP) != 0) {
		return false;
	}

	/* A zero-length write addresses the target and stops, so it cannot
	 * hold the bus for anything that follows.
	 */
	if (msg[i].len == 0) {
		return false;
	}

	if ((msg[i + 1].flags & (I2C_MSG_READ | I2C_MSG_RESTART)) != 0) {
		return false;
	}

	/* A zero-length append never completes.  The PDL arms the closing TX
	 * underflow only on the path that sends an address.
	 */
	return msg[i + 1].len != 0;
}

/**
 * @brief Test whether msg[j] and msg[j + 1] are consecutive reads the caller
 *        wants on the bus as one addressed transaction.
 *
 * @param[in] msg Message array passed to the transfer.
 * @param[in] num_msgs Number of messages in @p msg.
 * @param[in] j Index of the earlier message.
 *
 * @retval true Both messages belong to the same read run.
 * @retval false The run ends at msg[j].
 */
static bool i2c_infineon_reads_adjacent(struct i2c_msg *msg, uint8_t num_msgs, uint32_t j)
{
	if ((j + 1) >= num_msgs) {
		return false;
	}

	if ((msg[j].flags & I2C_MSG_STOP) != 0) {
		return false;
	}

	return ((msg[j + 1].flags & I2C_MSG_READ) != 0) &&
	       ((msg[j + 1].flags & I2C_MSG_RESTART) == 0);
}

/**
 * @brief Test whether msg[i + 1] continues the addressed read at msg[i].
 *
 * Read runs merge less often than write runs.  A held read leaves its closing
 * byte unacknowledged, and the hardware acknowledge that releases it is
 * enabled only for a buffer of at least two bytes that is not itself holding
 * the bus.  Only the buffer ending the run meets both, so runs of three or
 * more stay unmerged.
 *
 * Returning false costs a STOP and a fresh addressed read, which the I2C API
 * permits.  Returning true for a buffer that cannot release the byte stalls
 * until the transfer times out.
 *
 * Without the RX FIFO nothing acknowledges in hardware, so no buffer can
 * release a held closing byte and read runs are not merged.
 *
 * @param[in] dev I2C device instance.
 * @param[in] msg Message array passed to the transfer.
 * @param[in] num_msgs Number of messages in @p msg.
 * @param[in] i Index of the message being submitted.
 *
 * @retval true The bus stays held and the next buffer appends without a
 *              repeated START.
 * @retval false The run ends at msg[i].
 */
static bool i2c_infineon_read_run_continues(const struct device *dev, struct i2c_msg *msg,
					    uint8_t num_msgs, uint32_t i)
{
	const struct i2c_infineon_config *const config = dev->config;

	if (!config->controller_rx_fifo) {
		return false;
	}

	if (!i2c_infineon_reads_adjacent(msg, num_msgs, i)) {
		return false;
	}

	if (msg[i + 1].len < 2U) {
		return false;
	}

	return !i2c_infineon_reads_adjacent(msg, num_msgs, i + 1);
}

/**
 * @brief Submit one message, or a write followed by a read, to the controller.
 *
 * Completion arrives through the event handler rather than on return.
 *
 * @param[in] dev I2C device instance.
 * @param[in] address Seven-bit target address.
 * @param[in] tx Write buffer, or NULL when the submission only reads.
 * @param[in] tx_size Bytes in @p tx.  Zero with a non-NULL @p tx addresses the
 *                    target without transferring data, which is how a bus scan
 *                    probes.
 * @param[out] rx Read buffer, or NULL when the submission only writes.
 * @param[in] rx_size Bytes to read into @p rx.
 * @param[in] hold_bus Leave the bus held once the last phase completes, so the
 *                     next message can append to this transaction.
 * @param[in] append Continue the transaction the previous message left held,
 *                   emitting neither a START nor an address.
 *
 * @retval 0 Submitted.
 * @retval -EIO Neither buffer was supplied.
 */
static int i2c_infineon_controller_transfer_async(const struct device *dev, uint16_t address,
						  const void *tx, size_t tx_size, void *rx,
						  size_t rx_size, bool hold_bus, bool append)
{
	struct i2c_infineon_data *data = dev->data;
	const struct i2c_infineon_config *const config = dev->config;

	/*
	 * Writing the descriptors below during a transfer would corrupt it.
	 * To prevent this, the caller holds operation_sem and the event
	 * handler clears the state before giving transfer_sem.  The
	 * assertion catches a change that breaks either.
	 */
	__ASSERT(data->pending == I2C_INFINEON_PENDING_NONE,
		 "I2C transfer started while async state %u was still set", data->pending);

	data->rx_config.slaveAddress = (uint8_t)address;
	data->tx_config.slaveAddress = (uint8_t)address;

	data->rx_config.buffer = rx;
	data->rx_config.bufferSize = rx_size;

	data->tx_config.buffer = (void *)tx;
	data->tx_config.bufferSize = tx_size;

	if (tx_size) {
		data->pending = (rx_size) ? I2C_INFINEON_PENDING_TX_RX : I2C_INFINEON_PENDING_TX;
		data->tx_config.xferPending = (rx_size != 0u) || hold_bus;
		data->tx_config.continueXfer = append;

		/* A read following a write always re-addresses, so the read phase
		 * of a write-read pair never appends.  It still takes the hold,
		 * because a read run it continues into starts here.
		 */
		data->rx_config.xferPending = hold_bus;
		data->rx_config.continueXfer = false;

		Cy_SCB_I2C_MasterWrite(config->base, &data->tx_config, &data->context);
		/* Receive covered by interrupt handler - i2c_infineon_isr_handler() */
	} else if (rx_size) {
		data->pending = I2C_INFINEON_PENDING_RX;
		data->rx_config.xferPending = hold_bus;
		data->rx_config.continueXfer = append;
		Cy_SCB_I2C_MasterRead(config->base, &data->rx_config, &data->context);
	} else if (tx != NULL) {
		/* A zero-length write addresses the target and stops, which is
		 * how a bus scan probes.  It carries nothing to append and
		 * nothing worth holding the bus for, so it ignores the run
		 * flags and stands on its own.
		 */
		data->pending = I2C_INFINEON_PENDING_TX;
		data->tx_config.xferPending = false;
		data->tx_config.continueXfer = false;
		Cy_SCB_I2C_MasterWrite(config->base, &data->tx_config, &data->context);
	} else {
		return -EIO;
	}

	return 0;
}

/**
 * @brief Place a message array on the bus.
 *
 * Consecutive same-direction messages are merged into one addressed
 * transaction where the controller can express it, so an address and its
 * payload supplied as separate buffers reach the target as a single
 * transaction rather than one per buffer.
 *
 * @param[in] dev I2C device instance.
 * @param[in,out] msg Message array; read buffers are filled in place.
 * @param[in] num_msgs Number of messages in @p msg.
 * @param[in] addr Seven-bit target address.
 *
 * @retval 0 Every message completed.
 * @retval -EINVAL A message uses ten-bit addressing or carries a NULL buffer.
 * @retval -EIO
 *     - The bus could not be claimed for this caller.
 *     - A message failed on the bus.
 *     - A read took in more bytes than it asked for.
 * @retval -ETIMEDOUT A message did not complete within the bus timeout.
 */
static int i2c_infineon_transfer(const struct device *dev, struct i2c_msg *msg, uint8_t num_msgs,
				 uint16_t addr)
{
	DEVICE_DT_ASSUME_ANY(dev, IFX_I2C_COMPAT, IFX_I2C_FLAT_COMPAT);

	struct i2c_msg *tx_msg;
	struct i2c_msg *rx_msg;
	struct i2c_infineon_data *data = dev->data;
	const struct i2c_infineon_config *const config = dev->config;
	bool append = false;
	int ret;

	/* Acquire semaphore (block I2C transfer for another thread) */
	ret = k_sem_take(&data->operation_sem, K_FOREVER);
	if (ret < 0) {
		return -EIO;
	}

	/* Reference the device for the duration of the transfer. */
	(void)pm_device_runtime_get(dev);

	/* This function checks if msg.buf is not NULL and if
	 * target address is not 10 bit.
	 */
	if (i2c_infineon_msg_validate(msg, num_msgs) != 0) {
		(void)pm_device_runtime_put(dev);
		k_sem_give(&data->operation_sem);
		return -EINVAL;
	}

	data->error = false;
	data->rx_overrun = false;

	/* Enable I2C Interrupt */
	data->irq_cause |= I2C_INFINEON_EVENTS_MASK;

	/* Hold power state across the whole transfer; balanced on every exit. */
	pm_policy_device_power_lock_get(dev);

	for (uint32_t i = 0; i < num_msgs; i++) {
		bool hold_bus = false;

		tx_msg = NULL;
		rx_msg = NULL;

		if ((msg[i].flags & I2C_MSG_READ) != 0) {
			rx_msg = &msg[i];
			hold_bus = i2c_infineon_read_run_continues(dev, msg, num_msgs, i);
		} else {
			tx_msg = &msg[i];

			if (((i + 1) < num_msgs) && ((msg[i + 1].flags & I2C_MSG_READ) != 0)) {
				rx_msg = &msg[i + 1];
				i++;
				hold_bus = i2c_infineon_read_run_continues(dev, msg, num_msgs, i);
			} else {
				hold_bus = i2c_infineon_write_run_continues(msg, num_msgs, i);
			}
		}

		/*
		 * A count left on transfer_sem by an earlier event would end the
		 * wait below before this transfer completes.  Resetting here is
		 * safe: no transfer is running, so no real completion is lost.
		 */
		k_sem_reset(&data->transfer_sem);

		/* Initiate controller write and read transfer using tx_buff and rx_buff
		 * respectively
		 */
		ret = i2c_infineon_controller_transfer_async(
			dev, addr, (tx_msg == NULL) ? NULL : tx_msg->buf,
			(tx_msg == NULL) ? 0 : tx_msg->len, (rx_msg == NULL) ? NULL : rx_msg->buf,
			(rx_msg == NULL) ? 0 : rx_msg->len, hold_bus, append);

		if (ret < 0) {
			/* The submission never reached the bus, so no abort ran
			 * and a bus held by the previous message stays held,
			 * stretching SCL after this call returns.
			 */
			if (append) {
				(void)Cy_SCB_I2C_MasterSendStop(config->base, 1U, &data->context);
			}

			goto out;
		}

		append = hold_bus;

		/* Wait for the async transfer to complete, bounded by the
		 * per-bus transfer timeout.
		 */
		ret = k_sem_take(&data->transfer_sem, config->transfer_timeout);
		if (ret != 0) {
			/*
			 * An abort cannot recover a transfer that never
			 * completes, for example on a line held low: the SCB
			 * stays busy and every later transfer would time out.
			 * The abort still requests a STOP, but only disabling
			 * and re-enabling the SCB recovers it
			 * (Cy_SCB_I2C_MasterWrite() and Cy_SCB_I2C_MasterRead()
			 * documentation).  The reset runs whether or not the
			 * abort reached idle.
			 *
			 * The interrupt stays masked from the reset until the
			 * exit path has cleared the state, so a late completion
			 * cannot reach the next transfer.
			 */
			i2c_infineon_abort_request(dev);
			if (i2c_infineon_wait_controller_idle(dev) != 0) {
				LOG_WRN("I2C abort did not confirm controller idle; "
					"bus may be stuck");
			}

			irq_disable(config->irq_num);
			Cy_SCB_I2C_Disable(config->base, &data->context);
			i2c_infineon_enable(config, data);
			i2c_infineon_target_arm(dev);

			ret = -ETIMEDOUT;
			goto out;
		}

		/* Check for an error during the transfer */
		if (data->error) {
			/*
			 * The interrupt handler only requested the STOP.  Returning
			 * before it completes would start the next transfer on a
			 * busy controller, and the completion event the STOP
			 * raises would leave a count on transfer_sem that ends the
			 * next wait at once.
			 */
			if (i2c_infineon_wait_controller_idle(dev) != 0) {
				LOG_WRN("I2C controller did not go idle after an error");
			}

			ret = -EIO;
			goto out;
		}

		if (data->rx_overrun) {
			LOG_ERR("read acknowledged past the end of the buffer; "
				"target advanced further than requested");

			/* The transfer completed without error, so no abort ran
			 * and a bus held for the next message is still held.
			 */
			if (append) {
				(void)Cy_SCB_I2C_MasterSendStop(config->base, 1U, &data->context);
			}

			ret = -EIO;
			goto out;
		}
	}

	ret = 0;

out:
	/*
	 * Every exit after a submission passes through here.  After an abort,
	 * the STOP's completion event can still arrive and would end the next
	 * transfer's wait.  With the SCB interrupt masked, clear the async state
	 * and any count already posted, and drop the controller events from
	 * irq_cause so a completion that arrives later, after a failed wait for
	 * idle, never reaches the event handler.
	 */
	irq_disable(config->irq_num);
	data->pending = I2C_INFINEON_PENDING_NONE;
	k_sem_reset(&data->transfer_sem);
	data->irq_cause &= ~I2C_INFINEON_EVENTS_MASK;
	irq_enable(config->irq_num);

	pm_policy_device_power_lock_put(dev);
	(void)pm_device_runtime_put(dev);
	k_sem_give(&data->operation_sem);
	return ret;
}

static int i2c_infineon_init(const struct device *dev)
{
	DEVICE_DT_ASSUME_ANY(dev, IFX_I2C_COMPAT, IFX_I2C_FLAT_COMPAT);

	struct i2c_infineon_data *data = dev->data;
	const struct i2c_infineon_config *config = dev->config;
	int ret;
#if !defined(CONFIG_CLOCK_CONTROL_IFX_PERI_CLOCK_V2)
	cy_rslt_t result;
#endif

	/* Configure semaphores */
	ret = k_sem_init(&data->transfer_sem, 0, 1);
	if (ret < 0) {
		return ret;
	}

	ret = k_sem_init(&data->operation_sem, 1, 1);
	if (ret < 0) {
		return ret;
	}

	/* Configure dt provided device signals when available */
	ret = pinctrl_apply_state(config->pcfg, PINCTRL_STATE_DEFAULT);
	if (ret < 0) {
		return ret;
	}

#if !defined(CONFIG_CLOCK_CONTROL_IFX_PERI_CLOCK_V2)
	/* Connect this SCB to the peripheral clock */
	result = ifx_cat1_utils_peri_pclk_assign_divider(config->clk_dst, &data->clock);
	if (result != CY_RSLT_SUCCESS) {
		return -EIO;
	}
#endif

	/* Initial value for async operations */
	data->pending = I2C_INFINEON_PENDING_NONE;

	/* Seed this instance's mutable SCB config from the read-only template */
	data->scb_config = i2c_infineon_default_config;

	config->irq_config_func(dev);

	/* Bring the bus up at the data rate requested by the devicetree
	 * "clock-frequency" property instead of a fixed STANDARD speed, so a
	 * controller is usable at the configured rate without an explicit
	 * i2c_configure() call.
	 */
	ret = i2c_infineon_configure(dev, I2C_MODE_CONTROLLER |
						  i2c_map_dt_bitrate(config->controller_frequency));

	if (ret < 0) {
		return ret;
	}

	ret = pm_device_runtime_enable(dev);
	if (ret < 0) {
		return ret;
	}

	return 0;
}

#ifdef CONFIG_PM_DEVICE
static int i2c_infineon_pm_action(const struct device *dev, enum pm_device_action action)
{
	DEVICE_DT_ASSUME_ANY(dev, IFX_I2C_COMPAT, IFX_I2C_FLAT_COMPAT);

	struct i2c_infineon_data *const data = dev->data;
	const struct i2c_infineon_config *const config = dev->config;

	switch (action) {
	case PM_DEVICE_ACTION_SUSPEND:
		/* Refuse mid-transfer; the busy flag differs by role. */
		if (data->scb_config.i2cMode == CY_SCB_I2C_SLAVE) {
			if ((Cy_SCB_I2C_SlaveGetStatus(config->base, &data->context) &
			     (CY_SCB_I2C_SLAVE_RD_BUSY | CY_SCB_I2C_SLAVE_WR_BUSY)) != 0U) {
				return -EBUSY;
			}
		} else {
			if ((Cy_SCB_I2C_MasterGetStatus(config->base, &data->context) &
			     CY_SCB_I2C_MASTER_BUSY) != 0U) {
				return -EBUSY;
			}
		}
		/* Leave enabled for a wakeup source; gating would disable DeepSleep wake. */
		if (pm_device_wakeup_is_enabled(dev)) {
			break;
		}
		/* Clock gate the block; clock tree left untouched. */
		Cy_SCB_I2C_Disable(config->base, &data->context);
		break;
	case PM_DEVICE_ACTION_RESUME:
		/* Re-enable the block; configuration is retained. */
		i2c_infineon_enable(config, data);
		break;
#if defined(CONFIG_PM_S2RAM) || defined(CONFIG_PM_DEVICE_POWER_DOMAIN)
	case PM_DEVICE_ACTION_TURN_ON: {
		/*
		 * Power was lost: re-init the I2C block - re-apply pinctrl,
		 * re-assign the clock divider, and replay the retained config.
		 */
		int ret;
#if !defined(CONFIG_CLOCK_CONTROL_IFX_PERI_CLOCK_V2)
		cy_rslt_t result;
#endif

		ret = pinctrl_apply_state(config->pcfg, PINCTRL_STATE_DEFAULT);
		if (ret < 0) {
			return ret;
		}

#if !defined(CONFIG_CLOCK_CONTROL_IFX_PERI_CLOCK_V2)
		result = ifx_cat1_utils_peri_pclk_assign_divider(config->clk_dst, &data->clock);
		if (result != CY_RSLT_SUCCESS) {
			return -EIO;
		}
#endif

		ret = i2c_infineon_configure(dev, 0);
		if (ret < 0) {
			return ret;
		}

		/*
		 * Re-arm the target write buffer lost on power-down; the read
		 * buffer is re-armed on demand by the read-request event.
		 */
		i2c_infineon_target_arm(dev);
		break;
	}
#endif /* CONFIG_PM_S2RAM || CONFIG_PM_DEVICE_POWER_DOMAIN */
	default:
		return -ENOTSUP;
	}

	return 0;
}
#endif /* CONFIG_PM_DEVICE */

static void i2c_infineon_free(const struct device *dev)
{
	struct i2c_infineon_data *data = dev->data;
	const struct i2c_infineon_config *const config = dev->config;

	Cy_SCB_I2C_Disable(config->base, &data->context);
	Cy_SCB_I2C_DeInit(config->base);
}

static int i2c_infineon_target_register(const struct device *dev, struct i2c_target_config *cfg)
{
	DEVICE_DT_ASSUME_ANY(dev, IFX_I2C_COMPAT, IFX_I2C_FLAT_COMPAT);

	struct i2c_infineon_data *data = (struct i2c_infineon_data *)dev->data;

	if (!cfg) {
		return -EINVAL;
	}

	if (cfg->flags & I2C_TARGET_FLAGS_ADDR_10_BITS) {
		return -ENOTSUP;
	}

	data->p_target_config = cfg;
	data->target_address = (uint8_t)cfg->address;

	if (i2c_infineon_configure(dev, I2C_SPEED_SET(I2C_SPEED_FAST)) != 0) {
		/* Free I2C resource */
		i2c_infineon_free(dev);

		/* Release semaphore */
		k_sem_give(&data->operation_sem);
		return -EIO;
	}

	/* Arm the RX buffer so the first write after register is ACKed. */
	i2c_infineon_target_arm(dev);

	return 0;
}

static int i2c_infineon_target_unregister(const struct device *dev, struct i2c_target_config *cfg)
{
	DEVICE_DT_ASSUME_ANY(dev, IFX_I2C_COMPAT, IFX_I2C_FLAT_COMPAT);

	struct i2c_infineon_data *data = (struct i2c_infineon_data *)dev->data;
	const struct i2c_infineon_config *const config = dev->config;
	int ret;

	/* Only the target that is registered can be removed. */
	if ((data->p_target_config == NULL) || (cfg != data->p_target_config)) {
		return -EINVAL;
	}

	/*
	 * Mask the interrupt across the transition so stale INTR_S bits left
	 * by the target role cannot drive the handler while the SCB is being
	 * re-initialised. Reconfiguring below re-enables it.
	 */
	irq_disable(config->irq_num);

	data->p_target_config = NULL;
	data->irq_cause &= ~I2C_INFINEON_TARGET_EVENTS_MASK;

	/*
	 * Restoring controller operation is what makes this the inverse of
	 * target_register(). Reconfiguring de-initialises the SCB, brings it
	 * back up without the target address and re-enables the interrupt.
	 * Leaving the peripheral down instead would strand the instance: every
	 * later transfer on it would time out, and the only way back would be
	 * to register another target.
	 *
	 * The configuration applied is the one the controller last held, so a
	 * speed chosen by the application survives a target registration.
	 */
	ret = i2c_infineon_configure(dev, data->controller_config);
	if (ret < 0) {
		/*
		 * i2c_target_unregister() lists no errno for a hardware failure,
		 * and -EINVAL is the only error it documents.  The log keeps the
		 * underlying cause.
		 */
		LOG_ERR("target_unregister: could not restore controller mode (%d)", ret);
		return -EINVAL;
	}

	return 0;
}

/**
 * @brief SCB interrupt handler, shared by the controller and target roles.
 *
 * @param[in] dev I2C device instance.
 */
static void i2c_infineon_isr_handler(const struct device *dev)
{
	DEVICE_DT_ASSUME_ANY(dev, IFX_I2C_COMPAT, IFX_I2C_FLAT_COMPAT);

	struct i2c_infineon_data *data = (struct i2c_infineon_data *)dev->data;
	const struct i2c_infineon_config *const config = dev->config;

	/* The RX FIFO acknowledges in hardware until this handler stops it near
	 * the end of the buffer, so a late handler takes in bytes no message
	 * asked for and leaves the target advanced past them.
	 *
	 * More bytes in the FIFO than the transfer still wants is the overrun.
	 * The role and busy tests confine the comparison to a controller read.
	 * The PDL drains the FIFO and caps the reported count before the
	 * completion callback, so the check cannot wait until then.
	 */
	if (data->scb_config.useRxFifo && data->context.masterRdDir &&
	    ((data->context.masterStatus & CY_SCB_I2C_MASTER_BUSY) != 0U) &&
	    (Cy_SCB_GetNumInRxFifo(config->base) > data->context.masterBufferSize)) {
		data->rx_overrun = true;
	}

	Cy_SCB_I2C_Interrupt(config->base, &data->context);
}

static void i2c_infineon_cb_wrapper(const struct device *dev, uint32_t event)
{
	struct i2c_infineon_data *const data = dev->data;
	uint32_t anded_events = (data->irq_cause & (uint32_t)event);

	if (anded_events) {
		i2c_infineon_event_callback_t callback =
			(i2c_infineon_event_callback_t)data->callback_data.callback;
		callback(data->callback_data.callback_arg, anded_events);
	}
}

#ifdef CONFIG_I2C_INFINEON_BUS_RECOVERY
static void i2c_infineon_bitbang_set_scl(void *io_context, int state)
{
	const struct i2c_infineon_config *config = io_context;

	gpio_pin_set_dt(&config->scl, state);
}

static void i2c_infineon_bitbang_set_sda(void *io_context, int state)
{
	const struct i2c_infineon_config *config = io_context;

	gpio_pin_set_dt(&config->sda, state);
}

static int i2c_infineon_bitbang_get_sda(void *io_context)
{
	const struct i2c_infineon_config *config = io_context;

	return gpio_pin_get_dt(&config->sda) == 0 ? 0 : 1;
}

static int i2c_infineon_recover_bus(const struct device *dev)
{
	DEVICE_DT_ASSUME_ANY(dev, IFX_I2C_COMPAT, IFX_I2C_FLAT_COMPAT);

	const struct i2c_infineon_config *config = dev->config;
	struct i2c_infineon_data *data = dev->data;
	struct i2c_bitbang bitbang_ctx;
	struct i2c_bitbang_io bitbang_io = {
		.set_scl = i2c_infineon_bitbang_set_scl,
		.set_sda = i2c_infineon_bitbang_set_sda,
		.get_sda = i2c_infineon_bitbang_get_sda,
	};
	uint32_t bitrate_cfg;
	bool scb_was_enabled;
	int error = 0;

	if (!gpio_is_ready_dt(&config->scl)) {
		LOG_ERR("SCL GPIO device not ready");
		return -EIO;
	}

	if (!gpio_is_ready_dt(&config->sda)) {
		LOG_ERR("SDA GPIO device not ready");
		return -EIO;
	}

	k_sem_take(&data->operation_sem, K_FOREVER);

	/*
	 * Recovery must leave the SCB enabled or disabled as it found it.
	 * Sample it before the runtime PM get: RESUME enables the SCB
	 * unconditionally, so a sample taken after the get reads every
	 * runtime-suspended instance as enabled.  An unpowered instance counts
	 * as disabled, since its registers cannot be read.  The get then
	 * powers and resumes the instance for recovery, and the put hands it
	 * back to PM.
	 */
	scb_was_enabled = pm_device_is_powered(dev) &&
			  ((SCB_CTRL(config->base) & SCB_CTRL_ENABLED_Msk) != 0U);
	(void)pm_device_runtime_get(dev);

	/*
	 * An enabled SCB counts the bus as busy from SCL going low until it
	 * detects a STOP (I2C_STATUS.BUS_BUSY).  With the pins muxed to GPIO
	 * it can miss the STOP that ends recovery, stay busy, and time out
	 * every later transfer.  Disabling it for the duration clears
	 * BUS_BUSY and the PDL's master status.
	 */
	Cy_SCB_I2C_Disable(config->base, &data->context);

	/* Set up the scl and sda pins for the i2c bus */
	error = gpio_pin_configure_dt(&config->scl, GPIO_INPUT | GPIO_OUTPUT | GPIO_OPEN_DRAIN);
	if (error != 0) {
		LOG_ERR("failed to configure SCL GPIO (err %d)", error);
		goto restore;
	}

	error = gpio_pin_configure_dt(&config->sda, GPIO_INPUT | GPIO_OUTPUT | GPIO_OPEN_DRAIN);
	if (error != 0) {
		LOG_ERR("failed to configure SDA GPIO (err %d)", error);
		goto restore;
	}

	i2c_bitbang_init(&bitbang_ctx, &bitbang_io, (void *)config);

	bitrate_cfg = i2c_map_dt_bitrate(config->controller_frequency) | I2C_MODE_CONTROLLER;
	error = i2c_bitbang_configure(&bitbang_ctx, bitrate_cfg);
	if (error != 0) {
		LOG_ERR("failed to configure I2C bitbang (err %d)", error);
		goto restore;
	}

	/* Effectively reset the i2c bus via a bus clear procedure.
	 * This recovers an i2c sda line that is being held low.
	 * Described in the i2c_bitbang.c file and in section 3.1.16 of
	 * UM10204 rev. 7 i2c bus specification.
	 */
	error = i2c_bitbang_recover_bus(&bitbang_ctx);
	if (error != 0) {
		LOG_ERR("failed to recover bus (err %d)", error);
		goto restore;
	}

restore:

	/* Restore to a default state.*/
	(void)pinctrl_apply_state(config->pcfg, PINCTRL_STATE_DEFAULT);

	/* Re-enable only once the pins belong to the SCB again. */
	if (scb_was_enabled) {
		i2c_infineon_enable(config, data);
	}

	(void)pm_device_runtime_put(dev);
	k_sem_give(&data->operation_sem);

	return error;
}
#endif /* CONFIG_I2C_INFINEON_BUS_RECOVERY */

/* I2C API structure */
static DEVICE_API(i2c, i2c_infineon_driver_api) = {
	.configure = i2c_infineon_configure,
	.transfer = i2c_infineon_transfer,
	.get_config = i2c_infineon_get_config,
	.target_register = i2c_infineon_target_register,
	.target_unregister = i2c_infineon_target_unregister,
#ifdef CONFIG_I2C_INFINEON_BUS_RECOVERY
	.recover_bus = i2c_infineon_recover_bus,
#endif /* CONFIG_I2C_INFINEON_BUS_RECOVERY */
#ifdef CONFIG_I2C_RTIO
	.iodev_submit = i2c_iodev_submit_fallback,
#endif /* CONFIG_I2C_RTIO */
};

#if defined(CONFIG_CLOCK_CONTROL_IFX_PERI_CLOCK_V2)
#define I2C_INFINEON_PERI_CLOCK_INIT(n)
#elif defined(CONFIG_SOC_FAMILY_INFINEON_EDGE)
#define I2C_INFINEON_PERI_CLOCK_INIT(n)                                                            \
	.clock = {                                                                                 \
		.block = IFX_CAT1_PERIPHERAL_GROUP_ADJUST(                                         \
			DT_PROP_BY_IDX(DT_INST_PHANDLE(n, clocks), peri_group, 0),                 \
			DT_PROP_BY_IDX(DT_INST_PHANDLE(n, clocks), peri_group, 1),                 \
			DT_INST_PROP_BY_PHANDLE(n, clocks, div_type)),                             \
		.channel = DT_INST_PROP_BY_PHANDLE(n, clocks, channel),                            \
	},
#else
#define I2C_INFINEON_PERI_CLOCK_INIT(n)                                                            \
	.clock = {                                                                                 \
		.block = IFX_CAT1_PERIPHERAL_GROUP_ADJUST(                                         \
			DT_PROP_BY_IDX(DT_INST_PHANDLE(n, clocks), peri_group, 1),                 \
			DT_INST_PROP_BY_PHANDLE(n, clocks, div_type)),                             \
		.channel = DT_INST_PROP_BY_PHANDLE(n, clocks, channel),                            \
	},
#endif

#if defined(CONFIG_CLOCK_CONTROL_IFX_PERI_CLOCK_V2)
#define I2C_INFINEON_CLOCK_GET(n)                                                                  \
	.clk_dev = DEVICE_DT_GET(DT_PARENT(DT_INST_CLOCKS_CTLR(n))),                               \
	.clk_info = IFX_SCB_INST_CLK_PERI_SPEC(n),
#else
#define I2C_INFINEON_CLOCK_GET(n)
#endif

#ifdef CONFIG_I2C_INFINEON_BUS_RECOVERY
#define I2C_INFINEON_SCL_INIT(n) .scl = GPIO_DT_SPEC_INST_GET_OR(n, scl_gpios, {0}),
#define I2C_INFINEON_SDA_INIT(n) .sda = GPIO_DT_SPEC_INST_GET_OR(n, sda_gpios, {0}),
#else
#define I2C_INFINEON_SCL_INIT(n)
#define I2C_INFINEON_SDA_INIT(n)
#endif /* CONFIG_I2C_INFINEON_BUS_RECOVERY */

#define I2C_INFINEON_INIT_FUNC(n, t)                                                               \
	static void i2c_infineon_irq_config_func_##t##_##n(const struct device *dev)               \
	{                                                                                          \
		IRQ_CONNECT(IFX_SCB_INST_IRQN(n), IFX_SCB_INST_IRQ(n, priority),                   \
			    i2c_infineon_isr_handler, DEVICE_DT_INST_GET(n), 0);                   \
	}

/* Macros for I2C instance declaration */
#define I2C_INFINEON_INIT(n, t)                                                                    \
	IFX_SCB_ASSERT_SINGLE_MODE(n);                                                             \
	PINCTRL_DT_INST_DEFINE(n);                                                                 \
                                                                                                   \
	static void i2c_infineon_handle_events_func_##t##_##n(uint32_t event)                      \
	{                                                                                          \
		i2c_infineon_cb_wrapper(DEVICE_DT_INST_GET(n), event);                             \
	}                                                                                          \
                                                                                                   \
	I2C_INFINEON_INIT_FUNC(n, t)                                                               \
                                                                                                   \
	static const struct i2c_infineon_config i2c_infineon_cfg_##t##_##n = {                     \
		.pcfg = PINCTRL_DT_INST_DEV_CONFIG_GET(n),                                         \
		.controller_frequency = DT_INST_PROP_OR(n, clock_frequency, 100000),               \
		.base = (CySCB_Type *)IFX_SCB_INST_REG_ADDR(n),                                    \
		.irq_priority = IFX_SCB_INST_IRQ(n, priority),                                     \
		.irq_num = IFX_SCB_INST_IRQN(n),                                                   \
		.clk_dst = IFX_SCB_INST_CLK_DST(n),                                                \
		.irq_config_func = i2c_infineon_irq_config_func_##t##_##n,                         \
		.i2c_handle_events_func = i2c_infineon_handle_events_func_##t##_##n,               \
		.transfer_timeout = I2C_DT_INST_TRANSFER_TIMEOUT(n),                               \
		.controller_rx_fifo = !DT_INST_PROP(n, infineon_rx_fifo_disable),                  \
		I2C_INFINEON_CLOCK_GET(n)                                                          \
		I2C_INFINEON_SCL_INIT(n) I2C_INFINEON_SDA_INIT(n)};                                \
                                                                                                   \
	static struct i2c_infineon_data i2c_infineon_data_##t##_##n = {                            \
		.i2c_deep_sleep_param = {(CySCB_Type *)IFX_SCB_INST_REG_ADDR(n), NULL},            \
		.i2c_deep_sleep = {&Cy_SCB_I2C_DeepSleepCallback, CY_SYSPM_DEEPSLEEP,              \
				   CY_SYSPM_SKIP_BEFORE_TRANSITION,                                \
				   &i2c_infineon_data_##t##_##n.i2c_deep_sleep_param, NULL, NULL,  \
				   1},                                                             \
		I2C_INFINEON_PERI_CLOCK_INIT(n)};                                                  \
                                                                                                   \
	PM_DEVICE_DT_INST_DEFINE_FROM(n, IFX_SCB_INST_HW_NODE(n), i2c_infineon_pm_action);         \
                                                                                                   \
	I2C_DEVICE_DT_INST_DEFINE(n, i2c_infineon_init, PM_DEVICE_DT_INST_GET(n),                  \
				  &i2c_infineon_data_##t##_##n, &i2c_infineon_cfg_##t##_##n,       \
				  POST_KERNEL, CONFIG_I2C_INIT_PRIORITY, &i2c_infineon_driver_api);

DT_INST_FOREACH_STATUS_OKAY_VARGS(IFX_SCB_INST_IF_CHILD, I2C_INFINEON_INIT, scb)

DT_INST_FOREACH_STATUS_OKAY(IFX_SCB_ASSERT_CHILD)
DT_FOREACH_STATUS_OKAY(infineon_scb, IFX_SCB_ASSERT_HAS_MODE)

/*
 * A board may instead select the mode by overriding the SCB node's own
 * compatible with "infineon,i2c". Instance numbering restarts per
 * compatible, hence the token passed to I2C_INFINEON_INIT() to keep symbol
 * names distinct.
 */
#ifdef CONFIG_I2C_INFINEON_DEPRECATED_COMPAT
#warning "devicetree: 'infineon,i2c' is deprecated, enable the SCB's 'infineon,scb-i2c' child"
#endif
#undef DT_DRV_COMPAT
#define DT_DRV_COMPAT infineon_i2c
DT_INST_FOREACH_STATUS_OKAY_VARGS(I2C_INFINEON_INIT, dep)
