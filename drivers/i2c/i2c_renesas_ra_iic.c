/*
 * Copyright (c) 2024-2025 Renesas Electronics Corporation
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#define DT_DRV_COMPAT renesas_ra_iic

#include <zephyr/devicetree.h>
#include <zephyr/drivers/i2c.h>
#include <zephyr/drivers/pinctrl.h>
#include <zephyr/irq.h>
#include <zephyr/sys/minmax.h>
#include <zephyr/sys/util.h>
#include <zephyr/drivers/clock_control/renesas_ra_cgc.h>

#include <r_iic_master.h>
#include <r_iic_slave.h>
#include <errno.h>
#include <soc.h>

#if CONFIG_I2C_RENESAS_RA_IIC_BUS_RECOVERY
#include <zephyr/drivers/gpio.h>
#include "i2c_bitbang.h"
#endif /* CONFIG_I2C_RENESAS_RA_IIC_BUS_RECOVERY */

#include <zephyr/logging/log.h>
LOG_MODULE_REGISTER(renesas_ra_iic, CONFIG_I2C_LOG_LEVEL);

#include "i2c-priv.h"

#define OPERATION(msg) (((struct i2c_msg *)msg)->flags & I2C_MSG_RW_MASK)

#define TARGET_TIMEOUT_MS 25U

#define BUS_IDLE_US 100U

struct i2c_ra_iic_config {
	const struct pinctrl_dev_config *pcfg;
	const struct device *clock_dev;
	const struct clock_control_ra_subsys_cfg clock_subsys;
	uint32_t ctrl_rise_time_ns;
	uint32_t ctrl_fall_time_ns;
	uint32_t ctrl_noise_filter_stage;
	uint32_t ctrl_duty_cycle_percent;
	uint32_t max_bitrate_supported;
	k_timeout_t transfer_timeout;

#if CONFIG_I2C_RENESAS_RA_IIC_BUS_RECOVERY
	struct gpio_dt_spec scl;
	struct gpio_dt_spec sda;
#endif /* CONFIG_I2C_RENESAS_RA_IIC_BUS_RECOVERY */
};

struct i2c_ra_iic_data {
	iic_master_instance_ctrl_t control_ctrl;
	i2c_master_cfg_t ctrl_fconfig;
	i2c_master_event_t ctrl_event;
	iic_master_extended_cfg_t iic_ctrl_ext_cfg;
#ifdef CONFIG_I2C_TARGET
	iic_slave_instance_ctrl_t target_ctrl;
	i2c_slave_cfg_t target_fconfig;
	iic_slave_extended_cfg_t iic_target_ext_cfg;
	struct i2c_target_config *target_cfg;
	bool transaction_completed;
	bool target_no_data;
	bool target_nack;
	uint8_t target_timeouts;
	uint8_t target_max_timeouts;
	uint8_t target_scl_position;
	enum i2c_error_reason target_error;
#ifdef CONFIG_I2C_TARGET_BUFFER_MODE
	uint8_t target_buf[CONFIG_I2C_TARGET_RENESAS_RA_IIC_BUFFER_SIZE];
#else
	uint8_t target_buf;
#endif /* CONFIG_I2C_TARGET_BUFFER_MODE */
#endif /* CONFIG_I2C_TARGET */
	struct i2c_msg *ctrl_msg;
	struct k_mutex bus_mutex;
	struct k_sem complete_sem;
	uint32_t dev_config;
};

/* IIC clock setting calculation function. */
static int calc_iic_ctrl_clock_setting(const struct device *dev, const uint32_t ctrl_rate,
				       iic_master_clock_settings_t *clk_cfg);
#ifdef CONFIG_I2C_TARGET
static int calc_iic_target_clock_setting(const struct device *dev, const uint32_t target_rate,
					 iic_slave_clock_settings_t *clk_cfg);
#endif /* CONFIG_I2C_TARGET */

/* FSP interruption handlers. */
void iic_master_rxi_isr(void);
void iic_master_txi_isr(void);
void iic_master_tei_isr(void);
void iic_master_eri_isr(void);

#ifdef CONFIG_I2C_TARGET
void iic_slave_rxi_isr(void);
void iic_slave_txi_isr(void);
void iic_slave_tei_isr(void);
void iic_slave_eri_isr(void);
#endif /* CONFIG_I2C_TARGET */

static bool i2c_ra_iic_is_target(const struct i2c_ra_iic_data *data)
{
#ifdef CONFIG_I2C_TARGET
	return data->target_ctrl.open != 0U;
#else
	ARG_UNUSED(data);

	return false;
#endif /* CONFIG_I2C_TARGET */
}

struct ra_iic_ctrl_bitrate {
	uint32_t bitrate;
	uint32_t duty;
	uint32_t divider;
	uint32_t brl;
	uint32_t brh;
	uint32_t duty_error_percent;
};

static int i2c_ra_iic_configure(const struct device *dev, uint32_t dev_config)
{
	DEVICE_DT_INST_ASSUME_ANY(dev);

	const struct i2c_ra_iic_config *config = dev->config;
	struct i2c_ra_iic_data *data = (struct i2c_ra_iic_data *const)dev->data;
	uint32_t desire_bitrate;
	fsp_err_t fsp_err;
	int err;

	if (!(dev_config & I2C_MODE_CONTROLLER)) {
		LOG_ERR("Please configure I2C in Controller mode, target should be registered via "
			"i2c_target_register API");
		return -EIO;
	}

	switch (I2C_SPEED_GET(dev_config)) {
	case I2C_SPEED_STANDARD:
		desire_bitrate = I2C_MASTER_RATE_STANDARD;
		break;
	case I2C_SPEED_FAST:
		desire_bitrate = I2C_MASTER_RATE_FAST;
		break;
	case I2C_SPEED_FAST_PLUS:
		desire_bitrate = I2C_MASTER_RATE_FASTPLUS;
		break;
	default:
		LOG_ERR("%s: Invalid I2C speed rate flag: %d", __func__, I2C_SPEED_GET(dev_config));
		return -EIO;
	}

	if (desire_bitrate > config->max_bitrate_supported) {
		LOG_ERR("%s: Requested bitrate %u exceeds max supported bitrate %u", __func__,
			desire_bitrate, config->max_bitrate_supported);
		return -EIO;
	}

	k_mutex_lock(&data->bus_mutex, K_FOREVER);

	if (i2c_ra_iic_is_target(data)) {
		LOG_ERR("%s: A target is registered.", __func__);
		err = -EBUSY;
		goto RELEASE_BUS;
	}

	data->ctrl_fconfig.rate = desire_bitrate;

	/* Recalc clock setting after updating config. */
	err = calc_iic_ctrl_clock_setting(dev, data->ctrl_fconfig.rate,
					  &data->iic_ctrl_ext_cfg.clock_settings);
	if (err != 0) {
		LOG_ERR("Failed to calculate I2C clock settings");
		goto RELEASE_BUS;
	}

	fsp_err = R_IIC_MASTER_Close(&data->control_ctrl);
	if (fsp_err != FSP_SUCCESS) {
		LOG_ERR("Failed to close I2C controller instance. FSP_ERR=%d", fsp_err);
		err = -EIO;
		goto RELEASE_BUS;
	}
	fsp_err = R_IIC_MASTER_Open(&data->control_ctrl, &data->ctrl_fconfig);
	if (fsp_err != FSP_SUCCESS) {
		LOG_ERR("Failed to open I2C controller instance. FSP_ERR=%d", fsp_err);
		err = -EIO;
		goto RELEASE_BUS;
	}

	/* save current devconfig. */
	data->dev_config = dev_config;

RELEASE_BUS:
	k_mutex_unlock(&data->bus_mutex);

	return err;
}

static int i2c_ra_iic_get_config(const struct device *dev, uint32_t *dev_config)
{
	DEVICE_DT_INST_ASSUME_ANY(dev);

	struct i2c_ra_iic_data *data = (struct i2c_ra_iic_data *const)dev->data;
	*dev_config = data->dev_config;

	return 0;
}

static void i2c_ra_iic_ctrl_check_bus(struct i2c_ra_iic_data *data)
{
	const uint8_t outputs = R_IIC0_ICCR1_SCLO_Msk | R_IIC0_ICCR1_SDAO_Msk;
	const uint8_t inputs = R_IIC0_ICCR1_SCLI_Msk | R_IIC0_ICCR1_SDAI_Msk;
	R_IIC0_Type *reg = data->control_ctrl.p_reg;

	for (uint32_t us = 0U; us < BUS_IDLE_US; us++) {
		uint8_t lines = reg->ICCR1;

		if (reg->ICCR2_b.BBSY == 0U) {
			return;
		}

		if ((lines & outputs) != outputs) {
			break;
		}

		if ((lines & inputs) != inputs) {
			/* Another device uses the bus */
			return;
		}

		k_busy_wait(1U);
	}

	(void)R_IIC_MASTER_Abort(&data->control_ctrl);
}

static int i2c_ra_iic_transfer(const struct device *dev, struct i2c_msg *msgs, uint8_t num_msgs,
			       uint16_t addr)
{
	DEVICE_DT_INST_ASSUME_ANY(dev);

	const struct i2c_ra_iic_config *config = dev->config;
	struct i2c_ra_iic_data *data = (struct i2c_ra_iic_data *const)dev->data;
	struct i2c_msg *current, *next, *first;
	fsp_err_t fsp_err = FSP_SUCCESS;
	int ret = 0;

	/* Check for validity of all messages before transfer */
	current = msgs;

	/*
	 * Set I2C_MSG_RESTART flag on first message in order to send start
	 * condition
	 */
	current->flags |= I2C_MSG_RESTART;

	for (int i = 1; i <= num_msgs; i++) {
		if (((current->flags & I2C_MSG_READ) != 0U) && (current->len == 0U)) {
			LOG_ERR("%s: Zero-length read is not supported. Current/Total: [%d/%d]",
				__func__, i, num_msgs);
			ret = -EINVAL;
			break;
		}

		if (i < num_msgs) {
			next = current + 1;

			/*
			 * Restart condition between messages
			 * of different directions is required
			 */
			if (OPERATION(current) != OPERATION(next)) {
				if (!(next->flags & I2C_MSG_RESTART)) {
					LOG_ERR("%s: Restart condition between messages of "
						"different directions is required. Current/Total: "
						"[%d/%d]",
						__func__, i, num_msgs);
					ret = -EIO;
					break;
				}
			}

			/* Stop condition is only allowed on last message */
			if (current->flags & I2C_MSG_STOP) {
				LOG_ERR("%s: Invalid stop flag. Stop condition is only allowed on "
					"last message. Current/Total: [%d/%d]",
					__func__, i, num_msgs);
				ret = -EIO;
				break;
			}
		} else {
			current->flags |= I2C_MSG_STOP;
		}

		current++;
	}

	if (ret) {
		return ret;
	}

	k_mutex_lock(&data->bus_mutex, K_FOREVER);

	if (i2c_ra_iic_is_target(data)) {
		LOG_ERR("%s: A target is registered.", __func__);
		ret = -EBUSY;
		goto RELEASE_BUS;
	}

	/* Set destination address with configured address mode before sending msg. */

	i2c_master_addr_mode_t addr_mode = 0;

	if (((msgs[0].flags & I2C_MSG_ADDR_10_BITS) != 0U) ||
	    ((data->dev_config & I2C_ADDR_10_BITS) != 0U)) {
		addr_mode = I2C_MASTER_ADDR_MODE_10BIT;
	} else {
		addr_mode = I2C_MASTER_ADDR_MODE_7BIT;
	}

	R_IIC_MASTER_SlaveAddressSet(&data->control_ctrl, addr, addr_mode);

	i2c_ra_iic_ctrl_check_bus(data);

	/* Process input `msgs`. */

	current = msgs;

	while (num_msgs > 0) {
		const bool restarted = data->control_ctrl.restarted;
		unsigned int key = 0U;
		uint32_t len = 0U;

		/* Messages without a restart condition between them are a single transfer */
		first = current;
		do {
			len += current->len;
			current++;
			num_msgs--;
		} while ((num_msgs > 0) && ((current->flags & I2C_MSG_RESTART) == 0U));

		data->ctrl_msg = first;

		if (restarted) {
			key = irq_lock();
		}

		if (first->flags & I2C_MSG_READ) {
			fsp_err = R_IIC_MASTER_Read(&data->control_ctrl, first->buf, len,
						    num_msgs > 0);
		} else {
			fsp_err = R_IIC_MASTER_Write(&data->control_ctrl, first->buf, len,
						     num_msgs > 0);
		}

		if (restarted) {
			irq_unlock(key);
		}

		if (fsp_err != FSP_SUCCESS) {
			switch (fsp_err) {
			case FSP_ERR_INVALID_SIZE:
				LOG_ERR("%s: Provided number of bytes more than uint16_t size "
					"(65535) while DTC is used for data transfer.",
					__func__);
				break;
			case FSP_ERR_IN_USE:
				LOG_ERR("%s: Bus busy condition. Another transfer was in progress.",
					__func__);
				break;
			default:
				/* Should not reach here. */
				LOG_ERR("%s: Unknown error. FSP_ERR=%d\n", __func__, fsp_err);
				break;
			}

			ret = -EIO;
			goto RELEASE_BUS;
		}

		/* Wait for callback to return. */
		if (k_sem_take(&data->complete_sem, config->transfer_timeout) != 0) {
			LOG_ERR("%s: %s timed out.", __func__,
				(first->flags & I2C_MSG_READ) ? "Read" : "Write");
			(void)R_IIC_MASTER_Abort(&data->control_ctrl);
			k_sem_reset(&data->complete_sem);
			ret = -ETIMEDOUT;
			goto RELEASE_BUS;
		}

		/* Handle event msg from callback. */
		switch (data->ctrl_event) {
		case I2C_MASTER_EVENT_ABORTED:
			LOG_ERR("%s: %s failed.", __func__,
				(first->flags & I2C_MSG_READ) ? "Read" : "Write");
			i2c_ra_iic_ctrl_check_bus(data);
			ret = -EIO;
			goto RELEASE_BUS;
		case I2C_MASTER_EVENT_RX_COMPLETE:
			break;
		case I2C_MASTER_EVENT_TX_COMPLETE:
			break;
		default:
			break;
		}
	}

RELEASE_BUS:
	k_mutex_unlock(&data->bus_mutex);

	return ret;
}

static void i2c_ra_iic_ctrl_callback(i2c_master_callback_args_t *p_args)
{
	const struct device *dev = p_args->p_context;
	struct i2c_ra_iic_data *data = dev->data;

	data->ctrl_event = p_args->event;

	k_sem_give(&data->complete_sem);
}

#ifdef CONFIG_I2C_TARGET

static void i2c_ra_iic_target_send(struct i2c_ra_iic_data *data, uint8_t *buf, uint32_t len)
{
	static uint8_t released = 0xFFU;
	fsp_err_t fsp_err;

	data->target_no_data = (buf == NULL) || (len == 0U);
	if (data->target_no_data) {
		buf = &released;
		len = 1U;
	}

	fsp_err = R_IIC_SLAVE_Write(&data->target_ctrl, buf, len);
	__ASSERT_NO_MSG(fsp_err == FSP_SUCCESS);
}

static void i2c_ra_iic_target_stop(struct i2c_ra_iic_data *data)
{
	if (data->target_cfg->callbacks->stop != NULL) {
		data->target_cfg->callbacks->stop(data->target_cfg);
	}
}

static void i2c_ra_iic_target_set_nack(struct i2c_ra_iic_data *data, bool nack)
{
	R_IIC0_Type *reg = data->target_ctrl.p_reg;

	data->target_nack = nack;
	reg->ICMR3_b.ACKWP = 1U;
	reg->ICMR3_b.ACKBT = nack ? 1U : 0U;
	reg->ICMR3_b.ACKWP = 0U;
}

static void i2c_ra_iic_target_write_requested(struct i2c_ra_iic_data *data)
{
	const struct i2c_target_callbacks *target_cb = data->target_cfg->callbacks;

	if ((target_cb->write_requested != NULL) &&
	    (target_cb->write_requested(data->target_cfg) != 0)) {
		LOG_DBG("I2C target refuses the write");
		i2c_ra_iic_target_set_nack(data, true);
	}
}

static void i2c_ra_iic_target_receive(struct i2c_ra_iic_data *data)
{
	fsp_err_t fsp_err;

	fsp_err = R_IIC_SLAVE_Read(&data->target_ctrl, (uint8_t *)&data->target_buf,
				   data->target_nack ? 0U : sizeof(data->target_buf));
	__ASSERT_NO_MSG(fsp_err == FSP_SUCCESS);

	if (data->target_nack) {
		/* FSP has cleared the acknowledge bit, and sets it again after releasing SCL */
		i2c_ra_iic_target_set_nack(data, true);
	}
}

static void i2c_ra_iic_target_byte_received(struct i2c_ra_iic_data *data)
{
	bool more;

	if (data->target_nack) {
		return;
	}

#ifdef CONFIG_I2C_TARGET_BUFFER_MODE
	more = data->target_ctrl.loaded < data->target_ctrl.total;
#else
	const struct i2c_target_callbacks *target_cb = data->target_cfg->callbacks;

	more = (target_cb->write_received == NULL) ||
	       (target_cb->write_received(data->target_cfg, data->target_buf) == 0);
#endif /* CONFIG_I2C_TARGET_BUFFER_MODE */

	if (!more) {
		LOG_DBG("I2C target does not want to receive more data");
		i2c_ra_iic_target_set_nack(data, true);
	}
}

static void i2c_ra_iic_target_callback(i2c_slave_callback_args_t *p_args)
{
	const struct device *dev = p_args->p_context;
	struct i2c_ra_iic_data *data = dev->data;
	const struct i2c_target_callbacks *target_cb = data->target_cfg->callbacks;
	int err;
#ifdef CONFIG_I2C_TARGET_BUFFER_MODE
	uint8_t *buf = NULL;
	uint32_t len = 0U;
#endif /* CONFIG_I2C_TARGET_BUFFER_MODE */

	switch (p_args->event) {
	case I2C_SLAVE_EVENT_RX_REQUEST:
		if (data->target_fconfig.addr_mode == I2C_SLAVE_ADDR_MODE_10BIT) {
			/* A read also starts with a write of zero bytes: this is the first byte */
			i2c_ra_iic_target_write_requested(data);
		}
		i2c_ra_iic_target_receive(data);
		break;
	case I2C_SLAVE_EVENT_RX_COMPLETE:
#ifdef CONFIG_I2C_TARGET_BUFFER_MODE
		if ((p_args->bytes > 0) && (target_cb->buf_write_received != NULL)) {
			target_cb->buf_write_received(data->target_cfg, data->target_buf,
						      p_args->bytes);
		}
#endif /* CONFIG_I2C_TARGET_BUFFER_MODE */
		__fallthrough;
	case I2C_SLAVE_EVENT_TX_COMPLETE:
		if (data->transaction_completed) {
			i2c_ra_iic_target_stop(data);
		}
		break;

#ifdef CONFIG_I2C_TARGET_BUFFER_MODE
	case I2C_SLAVE_EVENT_RX_MORE_REQUEST:
		LOG_ERR("The buffer is full, target device cannot receive more data. Please "
			"increase I2C_TARGET_RENESAS_RA_IIC_BUFFER_SIZE");
		i2c_ra_iic_target_receive(data);
		break;
	case I2C_SLAVE_EVENT_TX_REQUEST:
		err = (target_cb->buf_read_requested != NULL)
			      ? target_cb->buf_read_requested(data->target_cfg, &buf, &len)
			      : -ENOSYS;
		if (err != 0) {
			LOG_DBG("I2C target doesn't provide data. Controller device will read "
				"0xFF.");
			buf = NULL;
		} else if ((buf == NULL) || (len == 0U)) {
			LOG_ERR("buf is NULL or len is 0, Controller device will read 0xFF");
		}
		i2c_ra_iic_target_send(data, buf, len);
		break;
	case I2C_SLAVE_EVENT_TX_MORE_REQUEST:
		if (!data->target_no_data) {
			LOG_ERR("Out of data to send to the controller device, Controller device "
				"will read 0xFF for the remaining bytes");
		}
		i2c_ra_iic_target_send(data, NULL, 0U);
		break;
#else  /* !CONFIG_I2C_TARGET_BUFFER_MODE */

	case I2C_SLAVE_EVENT_RX_MORE_REQUEST:
		i2c_ra_iic_target_receive(data);
		break;
	case I2C_SLAVE_EVENT_TX_REQUEST:
		err = (target_cb->read_requested != NULL)
			      ? target_cb->read_requested(data->target_cfg, &data->target_buf)
			      : -ENOSYS;
		if (err != 0) {
			LOG_DBG("I2C target doesn't provide data. Controller device will read "
				"0xFF.");
		}
		i2c_ra_iic_target_send(data, (err == 0) ? &data->target_buf : NULL, 1U);
		break;
	case I2C_SLAVE_EVENT_TX_MORE_REQUEST:
		if (data->target_no_data || (target_cb->read_processed == NULL)) {
			err = -ENODATA;
		} else {
			err = target_cb->read_processed(data->target_cfg, &data->target_buf);
			if (err != 0) {
				LOG_DBG("I2C target doesn't provide new data. Controller device "
					"will read 0xFF for the remaining bytes.");
			}
		}
		i2c_ra_iic_target_send(data, (err == 0) ? &data->target_buf : NULL, 1U);
		break;
#endif /* CONFIG_I2C_TARGET_BUFFER_MODE */
	case I2C_SLAVE_EVENT_ABORTED:
		if (target_cb->error != NULL) {
			target_cb->error(data->target_cfg, data->target_error);
		}
		break;
	case I2C_SLAVE_EVENT_GENERAL_CALL:
	default:
		break;
	}
}
#endif /* CONFIG_I2C_TARGET */

static int i2c_ra_iic_init(const struct device *dev)
{
	const struct i2c_ra_iic_config *config = dev->config;
	struct i2c_ra_iic_data *data = (struct i2c_ra_iic_data *)dev->data;
	fsp_err_t fsp_err;
	int ret = 0;

	/* Configure dt provided device signals when available */
	ret = pinctrl_apply_state(config->pcfg, PINCTRL_STATE_DEFAULT);

	if (ret < 0) {
		LOG_ERR("%s: pinctrl config failed.", __func__);
		return ret;
	}

	if (!device_is_ready(config->clock_dev)) {
		LOG_ERR("clock control device not ready");
		return -ENODEV;
	}

	k_mutex_init(&data->bus_mutex);
	k_sem_init(&data->complete_sem, 0, 1);

	switch (data->ctrl_fconfig.rate) {
	case I2C_MASTER_RATE_STANDARD:
	case I2C_MASTER_RATE_FAST:
	case I2C_MASTER_RATE_FASTPLUS:
		ret = calc_iic_ctrl_clock_setting(dev, data->ctrl_fconfig.rate,
						  &data->iic_ctrl_ext_cfg.clock_settings);
		if (ret != 0) {
			LOG_ERR("Failed to calculate I2C clock settings");
			break;
		}
		data->iic_ctrl_ext_cfg.timeout_mode = IIC_MASTER_TIMEOUT_MODE_SHORT;
		data->iic_ctrl_ext_cfg.timeout_scl_low = IIC_MASTER_TIMEOUT_SCL_LOW_DISABLED;

		data->ctrl_fconfig.p_extend = &data->iic_ctrl_ext_cfg;
		break;
	default:
		LOG_ERR("%s: Invalid I2C speed rate: %d", __func__, data->ctrl_fconfig.rate);
		return -ENOTSUP;
	}

	if (ret != 0) {
		return ret;
	}

	fsp_err = R_IIC_MASTER_Open(&data->control_ctrl, &data->ctrl_fconfig);
	__ASSERT(fsp_err == FSP_SUCCESS, "%s: Open iic controller failed. FSP_ERR=%d", __func__,
		 fsp_err);

	data->dev_config = I2C_MODE_CONTROLLER | i2c_map_dt_bitrate(data->ctrl_fconfig.rate);

#ifdef CONFIG_I2C_TARGET
	data->target_fconfig.p_extend = &data->iic_target_ext_cfg;
#endif /* CONFIG_I2C_TARGET */

	return 0;
}

static void calc_iic_ctrl_bitrate(const struct i2c_ra_iic_config *config, uint32_t total_brl_brh,
				  uint32_t brh, uint32_t divider, uint32_t peripheral_clock,
				  struct ra_iic_ctrl_bitrate *result)
{
	const uint32_t requested_duty = config->ctrl_duty_cycle_percent;
	uint32_t constant_add, divided_pclk, clock_edge, clock_rise_edge;

	/* A constant is added to BRL and BRH in all formulas. This constant is 3 + nf
	 * when CKS == 0, or 2 + nf when CKS != 0.
	 */
	if (divider == 0) {
		constant_add = 3 + config->ctrl_noise_filter_stage;
	} else {
		/* All dividers other than 0 use an addition of 2 + ctrl_noise_filter_stages. */
		constant_add = 2 + config->ctrl_noise_filter_stage;
	}

	divided_pclk = (peripheral_clock >> divider);

	clock_edge = (uint32_t)((uint64_t)((uint64_t)(divided_pclk) * (config->ctrl_rise_time_ns +
								       config->ctrl_fall_time_ns)) /
				1000000000);
	clock_rise_edge =
		(uint32_t)((uint64_t)((uint64_t)(divided_pclk)*config->ctrl_rise_time_ns) /
			   1000000000);

	result->bitrate = divided_pclk / (total_brl_brh + 2 * constant_add + clock_edge);
	result->duty = (clock_rise_edge + brh + constant_add) /
		       (clock_edge + total_brl_brh + 2 * constant_add) * 100;
	result->divider = divider;
	result->brh = brh;
	result->brl = total_brl_brh - brh;
	result->duty_error_percent =
		(result->duty > requested_duty ? result->duty - requested_duty
					       : requested_duty - result->duty) /
		requested_duty;

	LOG_DBG("%s: [input] total_brl_brh[%d] brh[%d] divider[%d]"
		" [output] bitrate[%u] duty[%u] divider[%u] brh[%u] brl[%u] "
		"duty_error_percent[%u]\n",
		__func__, total_brl_brh, brh, divider, result->bitrate, result->duty,
		result->divider, result->brh, result->brl, result->duty_error_percent);
}

static int calc_iic_ctrl_clock_setting(const struct device *dev, const uint32_t ctrl_rate,
				       iic_master_clock_settings_t *clk_cfg)
{
	const struct i2c_ra_iic_config *config = dev->config;
	const uint32_t ctrl_noise_filter_stage = config->ctrl_noise_filter_stage;
	const uint32_t requested_duty = config->ctrl_duty_cycle_percent;
	struct ra_iic_ctrl_bitrate bitrate = {};
	uint32_t peripheral_clock;
	uint32_t min_brh, min_brl_brh, total_brl_brh;
	uint32_t divided_pclk, constant_add, requested_bitrate;
	int ret;

	switch (ctrl_rate) {
	case I2C_MASTER_RATE_STANDARD:
	case I2C_MASTER_RATE_FAST:
	case I2C_MASTER_RATE_FASTPLUS:
		requested_bitrate = ctrl_rate;
		break;
	default:
		LOG_ERR("%s: Invalid I2C speed rate: %d", __func__, ctrl_rate);
		return -EINVAL;
	}

	ret = clock_control_get_rate(config->clock_dev,
				     (clock_control_subsys_t)&config->clock_subsys,
				     &peripheral_clock);
	if (ret != 0) {
		return ret;
	}

	/* Start with maximum possible bitrate. */
	min_brh = ctrl_noise_filter_stage + 1;
	min_brl_brh = 2 * min_brh;

	calc_iic_ctrl_bitrate(config, min_brl_brh, min_brh, 0, peripheral_clock, &bitrate);

	/* Start with the smallest divider because it gives the most resolution. */
	constant_add = 3 + ctrl_noise_filter_stage;

	for (uint32_t temp_divider = 0; temp_divider <= 7; ++temp_divider) {
		struct ra_iic_ctrl_bitrate temp_bitrate = {};
		uint32_t temp_brh, clock_edge;

		if (1 == temp_divider) {
			/* All dividers other than 0 use an addition of 2 +
			 * ctrl_noise_filter_stages.
			 */
			constant_add = 2 + ctrl_noise_filter_stage;
		}

		/* If the requested bitrate cannot be achieved with this divider, continue.
		 */
		divided_pclk = (peripheral_clock >> temp_divider);

		clock_edge = (uint32_t)((uint64_t)((uint64_t)(divided_pclk) *
						   (config->ctrl_rise_time_ns +
						    config->ctrl_fall_time_ns)) /
					1000000000);

		total_brl_brh = DIV_ROUND_UP(divided_pclk, requested_bitrate) - clock_edge -
				(2 * constant_add);

		if ((total_brl_brh > 62) || (total_brl_brh < min_brl_brh)) {
			continue;
		}

		temp_brh = total_brl_brh * requested_duty / 100;

		if (temp_brh < min_brh) {
			temp_brh = min_brh;
		}

		/* Calculate the actual bitrate and duty cycle. */
		calc_iic_ctrl_bitrate(config, total_brl_brh, temp_brh, temp_divider,
				      peripheral_clock, &temp_bitrate);

		/* Adjust duty cycle down if it helps. */
		while (temp_bitrate.duty > requested_duty) {
			struct ra_iic_ctrl_bitrate new_bitrate = {};

			temp_brh--;

			if ((temp_brh < min_brh) || ((total_brl_brh - temp_brh) > 31)) {
				break;
			}

			calc_iic_ctrl_bitrate(config, total_brl_brh, temp_brh, temp_divider,
					      peripheral_clock, &new_bitrate);

			if (new_bitrate.duty_error_percent < temp_bitrate.duty_error_percent) {
				temp_bitrate = new_bitrate;
			} else {
				break;
			}
		}

		/* Adjust duty cycle up if it helps. */
		while (temp_bitrate.duty < requested_duty) {
			struct ra_iic_ctrl_bitrate new_bitrate = {};

			temp_brh++;

			if ((temp_brh > total_brl_brh) || (temp_brh > 31) ||
			    ((total_brl_brh - temp_brh) < min_brh)) {
				break;
			}

			calc_iic_ctrl_bitrate(config, total_brl_brh, temp_brh, temp_divider,
					      peripheral_clock, &new_bitrate);

			if (new_bitrate.duty_error_percent < temp_bitrate.duty_error_percent) {
				temp_bitrate = new_bitrate;
			} else {
				break;
			}
		}

		if ((temp_bitrate.brh < 32) && (temp_bitrate.brl < 32)) {
			/* Valid setting found. */
			bitrate = temp_bitrate;
			break;
		}
	}

	clk_cfg->brl_value = bitrate.brl;
	clk_cfg->brh_value = bitrate.brh;
	clk_cfg->cks_value = bitrate.divider;

	LOG_DBG("%s: [input] rate[%u] [output] brl[%u] brh[%u] cks[%u]\n", __func__, ctrl_rate,
		clk_cfg->brl_value, clk_cfg->brh_value, clk_cfg->cks_value);

	return 0;
}

#ifdef CONFIG_I2C_TARGET
static int calc_iic_target_clock_setting(const struct device *dev, const uint32_t target_rate,
					 iic_slave_clock_settings_t *clk_cfg)
{
	const struct i2c_ra_iic_config *config = dev->config;
	struct i2c_ra_iic_data *data = dev->data;
	uint32_t requested_delay_ns;
	uint32_t peripheral_clock;
	uint32_t min_brl, brl;
	uint8_t cks;
	int ret;

	ret = clock_control_get_rate(config->clock_dev,
				     (clock_control_subsys_t)&config->clock_subsys,
				     &peripheral_clock);
	if (ret != 0) {
		return ret;
	}

	if (target_rate == I2C_SLAVE_RATE_FASTPLUS) {
		requested_delay_ns = 120 + 50;
	} else if (target_rate == I2C_SLAVE_RATE_FAST) {
		requested_delay_ns = 300 + 100;
	} else {
		requested_delay_ns = 1000 + 250;
	}

	for (cks = 0U;; cks++) {
		brl = (uint32_t)(((uint64_t)(peripheral_clock >> cks) * requested_delay_ns) /
				 NSEC_PER_SEC);
		if (brl <= R_IIC0_ICBRL_BRL_Msk) {
			break;
		}
	}

	min_brl = data->iic_target_ext_cfg.clock_settings.digital_filter_stages + 1;
	clk_cfg->cks_value = cks;
	clk_cfg->brl_value = max(brl, min_brl);

	data->target_max_timeouts =
		DIV_ROUND_UP((peripheral_clock >> cks) / MSEC_PER_SEC * TARGET_TIMEOUT_MS, BIT(16));

	return 0;
}

static int i2c_ra_iic_target_register(const struct device *dev, struct i2c_target_config *cfg)
{
	DEVICE_DT_INST_ASSUME_ANY(dev);

	struct i2c_ra_iic_data *data = dev->data;
	fsp_err_t fsp_err;
	unsigned int key;
	int ret;

	if (!cfg) {
		return -EINVAL;
	}

	k_mutex_lock(&data->bus_mutex, K_FOREVER);

	if (i2c_ra_iic_is_target(data)) {
		LOG_ERR("%s: A target is registered.", __func__);
		ret = -EBUSY;
		goto RELEASE_BUS;
	}

	if (data->control_ctrl.open == 0) {
		LOG_ERR("%s: I2C Controller instance is not opened.", __func__);
		ret = -EIO;
		goto RELEASE_BUS;
	}

	data->target_fconfig.rate = data->ctrl_fconfig.rate;

	ret = calc_iic_target_clock_setting(dev, data->target_fconfig.rate,
					    &data->iic_target_ext_cfg.clock_settings);
	if (ret != 0) {
		LOG_ERR("Failed to calculate I2C Target clock settings");
		ret = -EIO;
		goto RELEASE_BUS;
	}

	fsp_err = R_IIC_MASTER_Close(&data->control_ctrl);
	if (fsp_err != FSP_SUCCESS) {
		LOG_ERR("%s: Failed to close I2C Controller instance. FSP_ERR=%d", __func__,
			fsp_err);
		ret = -EIO;
		goto RELEASE_BUS;
	}

	if (I2C_TARGET_FLAGS_ADDR_10_BITS & cfg->flags) {
		data->target_fconfig.addr_mode = I2C_SLAVE_ADDR_MODE_10BIT;
	} else {
		data->target_fconfig.addr_mode = I2C_SLAVE_ADDR_MODE_7BIT;
	}
	data->target_cfg = cfg;
	data->target_nack = false;
	data->target_fconfig.slave = cfg->address;

	data->target_fconfig.p_callback = i2c_ra_iic_target_callback;

	key = irq_lock();
	fsp_err = R_IIC_SLAVE_Open(&data->target_ctrl, &data->target_fconfig);
	irq_unlock(key);

	if (fsp_err != FSP_SUCCESS) {
		LOG_ERR("%s: Failed to enter I2C Target mode. Try to re-open Controller mode",
			__func__);
		data->target_cfg = NULL;
		fsp_err = R_IIC_MASTER_Open(&data->control_ctrl, &data->ctrl_fconfig);
		if (fsp_err != FSP_SUCCESS) {
			LOG_ERR("Failed to re-open I2C Controller instance: %s", dev->name);
		}
		ret = -EIO;
	}

RELEASE_BUS:
	k_mutex_unlock(&data->bus_mutex);

	return ret;
}

static int i2c_ra_iic_target_unregister(const struct device *dev, struct i2c_target_config *cfg)
{
	DEVICE_DT_INST_ASSUME_ANY(dev);

	struct i2c_ra_iic_data *data = dev->data;
	fsp_err_t fsp_err;
	unsigned int key;
	int ret = 0;

	k_mutex_lock(&data->bus_mutex, K_FOREVER);

	if (data->target_cfg != cfg) {
		ret = -EINVAL;
		goto RELEASE_BUS;
	}

	if (data->target_ctrl.open == 0) {
		LOG_ERR("%s: I2C Target instance is not opened.", __func__);
		ret = -EINVAL;
		goto RELEASE_BUS;
	}

	key = irq_lock();
	fsp_err = R_IIC_SLAVE_Close(&data->target_ctrl);
	irq_unlock(key);

	if (fsp_err != FSP_SUCCESS) {
		LOG_ERR("%s: Failed to close I2C Target instance. FSP_ERR=%d", __func__, fsp_err);
		ret = -EIO;
		goto RELEASE_BUS;
	}

	data->target_cfg = NULL;

	fsp_err = R_IIC_MASTER_Open(&data->control_ctrl, &data->ctrl_fconfig);
	if (fsp_err != FSP_SUCCESS) {
		LOG_ERR("Failed to re-open I2C Controller instance: %s", dev->name);
		ret = -EIO;
	}
RELEASE_BUS:
	k_mutex_unlock(&data->bus_mutex);

	return ret;
}

#endif /* CONFIG_I2C_TARGET */

#if CONFIG_I2C_RENESAS_RA_IIC_BUS_RECOVERY
static void i2c_ra_iic_bitbang_set_scl(void *io_context, int state)
{
	const struct i2c_ra_iic_config *config = io_context;

	gpio_pin_set_dt(&config->scl, state);
}

static void i2c_ra_iic_bitbang_set_sda(void *io_context, int state)
{
	const struct i2c_ra_iic_config *config = io_context;

	gpio_pin_set_dt(&config->sda, state);
}

static int i2c_ra_iic_bitbang_get_sda(void *io_context)
{
	const struct i2c_ra_iic_config *config = io_context;

	return gpio_pin_get_dt(&config->sda) == 0 ? 0 : 1;
}

static int i2c_ra_iic_recover(const struct device *dev)
{
	DEVICE_DT_INST_ASSUME_ANY(dev);

	const struct i2c_ra_iic_config *config = dev->config;
	struct i2c_ra_iic_data *data = dev->data;
	struct i2c_bitbang bitbang_ctx;
	struct i2c_bitbang_io bitbang_io = {
		.set_scl = i2c_ra_iic_bitbang_set_scl,
		.set_sda = i2c_ra_iic_bitbang_set_sda,
		.get_sda = i2c_ra_iic_bitbang_get_sda,
	};

	uint32_t bitrate_cfg;
	fsp_err_t fsp_err;
	int ret = 0;

	if (!gpio_is_ready_dt(&config->scl)) {
		LOG_ERR("SCL GPIO device not ready");
		return -EIO;
	}

	if (!gpio_is_ready_dt(&config->sda)) {
		LOG_ERR("SDA GPIO device not ready");
		return -EIO;
	}

	k_mutex_lock(&data->bus_mutex, K_FOREVER);

	if (i2c_ra_iic_is_target(data)) {
		LOG_ERR("%s: A target is registered.", __func__);
		k_mutex_unlock(&data->bus_mutex);
		return -EBUSY;
	}

	/* Stop the IIC peripheral: disables its interrupts so that the
	 * bit-banged clocks/STOP cannot raise spurious IIC events.
	 */
	fsp_err = R_IIC_MASTER_Close(&data->control_ctrl);
	if (fsp_err != FSP_SUCCESS) {
		LOG_WRN("Failed to close I2C controller (FSP_ERR=%d)", fsp_err);
	}

	ret = gpio_pin_configure_dt(&config->scl, GPIO_OUTPUT_HIGH);
	if (ret != 0) {
		LOG_ERR("Failed to configure SCL GPIO (err %d)", ret);
		goto restore;
	}

	ret = gpio_pin_configure_dt(&config->sda, GPIO_OUTPUT_HIGH);
	if (ret != 0) {
		LOG_ERR("Failed to configure SDA GPIO (err %d)", ret);
		goto restore;
	}

	i2c_bitbang_init(&bitbang_ctx, &bitbang_io, (void *)config);

	bitrate_cfg = i2c_map_dt_bitrate(data->ctrl_fconfig.rate) | I2C_MODE_CONTROLLER;

	ret = i2c_bitbang_configure(&bitbang_ctx, bitrate_cfg);
	if (ret != 0) {
		LOG_ERR("Failed to configure I2C bitbang (err %d)", ret);
		goto restore;
	}

	ret = i2c_bitbang_recover_bus(&bitbang_ctx);
	if (ret != 0) {
		LOG_ERR("Failed to recover bus (err %d)", ret);
		goto restore;
	}

restore:
	(void)pinctrl_apply_state(config->pcfg, PINCTRL_STATE_DEFAULT);

	/* Drop any completion event signalled before or during the recovery. */
	k_sem_reset(&data->complete_sem);

	/* Full IIC reset with the pins back on the peripheral: clears BBSY/MST
	 * and the FSP transfer state left over from the failed transfer.
	 */
	fsp_err = R_IIC_MASTER_Open(&data->control_ctrl, &data->ctrl_fconfig);
	if (fsp_err != FSP_SUCCESS) {
		LOG_ERR("Failed to reopen I2C controller (FSP_ERR=%d)", fsp_err);
		ret = -EIO;
	}

	k_mutex_unlock(&data->bus_mutex);

	return ret;
}
#endif /* CONFIG_I2C_RENESAS_RA_IIC_BUS_RECOVERY */

static DEVICE_API(i2c, i2c_ra_iic_driver_api) = {
	.configure = i2c_ra_iic_configure,
	.get_config = i2c_ra_iic_get_config,
	.transfer = i2c_ra_iic_transfer,
#ifdef CONFIG_I2C_RTIO
	.iodev_submit = i2c_iodev_submit_fallback,
#endif /* CONFIG_I2C_RTIO */
#ifdef CONFIG_I2C_TARGET
	.target_register = i2c_ra_iic_target_register,
	.target_unregister = i2c_ra_iic_target_unregister,
#endif /* CONFIG_I2C_TARGET */
#if CONFIG_I2C_RENESAS_RA_IIC_BUS_RECOVERY
	.recover_bus = i2c_ra_iic_recover,
#endif /* CONFIG_I2C_RENESAS_RA_IIC_BUS_RECOVERY */
};

static void i2c_ra_iic_ctrl_next_msg(struct i2c_ra_iic_data *data)
{
	iic_master_instance_ctrl_t *ctrl = &data->control_ctrl;

	while ((ctrl->remain > 0U) && (ctrl->loaded == data->ctrl_msg->len)) {
		data->ctrl_msg++;
		ctrl->p_buff = data->ctrl_msg->buf;
		ctrl->loaded = 0U;
	}
}

#ifdef CONFIG_I2C_TARGET

static void i2c_ra_iic_target_end_transfer(struct i2c_ra_iic_data *data, uint8_t conditions)
{
	iic_slave_instance_ctrl_t *ctrl = &data->target_ctrl;
	R_IIC0_Type *reg = ctrl->p_reg;
	i2c_slave_callback_args_t args = {
		.p_context = ctrl->p_context,
		.bytes = ctrl->transaction_count,
		.event = (ctrl->direction == IIC_SLAVE_TRANSFER_DIR_MASTER_WRITE_SLAVE_READ)
				 ? I2C_SLAVE_EVENT_RX_COMPLETE
				 : I2C_SLAVE_EVENT_TX_COMPLETE,
	};

	data->transaction_completed = (conditions & R_IIC0_ICSR2_STOP_Msk) != 0U;
	i2c_ra_iic_target_set_nack(data, false);

	reg->ICIER = R_IIC0_ICIER_RIE_Msk | R_IIC0_ICIER_TIE_Msk;
	reg->ICFER_b.TMOE = 0U;
	reg->ICSR2 = (uint8_t)~(conditions | R_IIC0_ICSR2_NACKF_Msk | R_IIC0_ICSR2_TEND_Msk |
				R_IIC0_ICSR2_TMOF_Msk);

	ctrl->notify_request = false;
	ctrl->do_dummy_read = false;
	ctrl->transaction_count = 0U;
	ctrl->direction = IIC_SLAVE_TRANSFER_DIR_NOT_ESTABLISHED;

	i2c_ra_iic_target_callback(&args);
	R_BSP_IrqStatusClear(R_FSP_CurrentIrqGet());

	if (!data->transaction_completed) {
		/* This was a restart condition, and the stop condition is still to be reported */
		reg->ICIER |= R_IIC0_ICIER_SPIE_Msk;
	}
}

static bool i2c_ra_iic_target_timed_out(struct i2c_ra_iic_data *data)
{
	R_IIC0_Type *reg = data->target_ctrl.p_reg;
	uint8_t position = (uint8_t)((reg->ICMR1_b.BC << 1U) | reg->ICCR1_b.SCLI);

	if (position != data->target_scl_position) {
		data->target_scl_position = position;
		data->target_timeouts = 0U;
	}

	data->target_timeouts++;

	return data->target_timeouts >= data->target_max_timeouts;
}

static void i2c_ra_iic_target_eri(struct i2c_ra_iic_data *data)
{
	R_IIC0_Type *reg = data->target_ctrl.p_reg;
	/* The enable bits have the same positions. A request can remain from a disabled source. */
	uint8_t status = reg->ICSR2 & reg->ICIER;
	uint8_t conditions = status & (R_IIC0_ICSR2_START_Msk | R_IIC0_ICSR2_STOP_Msk);

	if (((status & R_IIC0_ICSR2_TMOF_Msk) != 0U) &&
	    ((conditions != 0U) || !i2c_ra_iic_target_timed_out(data))) {
		/* The transfer has ended or can still go on: only restart the counter */
		reg->ICFER_b.TMOE = 0U;
		reg->ICSR2 = (uint8_t)~R_IIC0_ICSR2_TMOF_Msk;
		reg->ICFER_b.TMOE = 1U;
		status &= (uint8_t)~R_IIC0_ICSR2_TMOF_Msk;
	}

	if ((status & (R_IIC0_ICSR2_TMOF_Msk | R_IIC0_ICSR2_AL_Msk)) != 0U) {
		data->target_error = ((status & R_IIC0_ICSR2_TMOF_Msk) != 0U)
					     ? I2C_ERROR_TIMEOUT
					     : I2C_ERROR_ARBITRATION;
		i2c_ra_iic_target_set_nack(data, false);
		iic_slave_eri_isr();
		return;
	}

	if (conditions != 0U) {
		i2c_ra_iic_target_end_transfer(data, conditions);
		return;
	}

	if ((status & R_IIC0_ICSR2_NACKF_Msk) != 0U) {
		/* Release SCL after a NACK from the controller */
		(void)reg->ICDRR;
		reg->ICIER &= (uint8_t)~R_IIC0_ICIER_NAKIE_Msk;
		data->target_timeouts = 0U;
	}

	R_BSP_IrqStatusClear(R_FSP_CurrentIrqGet());
}

static void i2c_ra_iic_target_end_previous(struct i2c_ra_iic_data *data)
{
	R_IIC0_Type *reg = data->target_ctrl.p_reg;

	if ((reg->ICSR2 & reg->ICIER & (R_IIC0_ICSR2_START_Msk | R_IIC0_ICSR2_STOP_Msk)) != 0U) {
		i2c_ra_iic_target_eri(data);
	}
}

static void i2c_ra_iic_target_rxi(struct i2c_ra_iic_data *data)
{
	iic_slave_instance_ctrl_t *ctrl = &data->target_ctrl;
	R_IIC0_Type *reg = ctrl->p_reg;

	data->target_timeouts = 0U;
	i2c_ra_iic_target_end_previous(data);

	if (ctrl->do_dummy_read) {
		iic_slave_rxi_isr();
		i2c_ra_iic_target_byte_received(data);
		return;
	}

	/*
	 * This is the address. Reading ICDRR releases SCL, and FSP clears the old flags only after
	 * that. It can lose a stop condition that follows at once, after a write of zero bytes.
	 */
	R_BSP_IrqStatusClear(R_FSP_CurrentIrqGet());
	reg->ICSR2 = (uint8_t)~(R_IIC0_ICSR2_START_Msk | R_IIC0_ICSR2_STOP_Msk);
	reg->ICIER = R_IIC0_ICIER_RIE_Msk | R_IIC0_ICIER_TIE_Msk | R_IIC0_ICIER_STIE_Msk |
		     R_IIC0_ICIER_SPIE_Msk | R_IIC0_ICIER_TMOIE_Msk;
	ctrl->do_dummy_read = true;

	if (data->target_fconfig.addr_mode == I2C_SLAVE_ADDR_MODE_7BIT) {
		i2c_ra_iic_target_write_requested(data);
	}

	/* FSP does this only when the first byte arrives */
	reg->ICFER_b.TMOE = 1U;

	(void)reg->ICDRR;
}

static void i2c_ra_iic_target_txi(struct i2c_ra_iic_data *data)
{
	data->target_timeouts = 0U;
	i2c_ra_iic_target_end_previous(data);

	R_BSP_IrqStatusClear(R_FSP_CurrentIrqGet());
	if (data->target_ctrl.p_reg->ICSR2_b.TDRE == 0U) {
		/* Left over from a read that has ended */
		return;
	}

	iic_slave_txi_isr();
}
#endif /* CONFIG_I2C_TARGET */

static void iic_rxi_isr(const struct device *dev)
{
	struct i2c_ra_iic_data *data = dev->data;

#ifdef CONFIG_I2C_TARGET
	if (data->target_ctrl.open) {
		i2c_ra_iic_target_rxi(data);
		return;
	}
#endif /* CONFIG_I2C_TARGET */

	i2c_ra_iic_ctrl_next_msg(data);
	iic_master_rxi_isr();
}

static void iic_txi_isr(const struct device *dev)
{
	struct i2c_ra_iic_data *data = dev->data;

#ifdef CONFIG_I2C_TARGET
	if (data->target_ctrl.open) {
		i2c_ra_iic_target_txi(data);
		return;
	}
#endif /* CONFIG_I2C_TARGET */

	i2c_ra_iic_ctrl_next_msg(data);
	iic_master_txi_isr();
}

static void iic_tei_isr(const struct device *dev)
{
	struct i2c_ra_iic_data *data = dev->data;
	iic_master_instance_ctrl_t *ctrl = &data->control_ctrl;

#ifdef CONFIG_I2C_TARGET
	if (data->target_ctrl.open) {
		data->target_timeouts = 0U;
		iic_slave_tei_isr();
		return;
	}
#endif /* CONFIG_I2C_TARGET */

	if (ctrl->err || (ctrl->p_reg->ICSR2_b.NACKF == 1U)) {
		ctrl->p_reg->ICIER_b.TEIE = 0U;
		FSP_REGISTER_READ(ctrl->p_reg->ICIER);
		R_BSP_IrqStatusClear(R_FSP_CurrentIrqGet());
		return;
	}

	iic_master_tei_isr();
}

static void iic_eri_isr(const struct device *dev)
{
	const uint8_t events = R_IIC0_ICSR2_TMOF_Msk | R_IIC0_ICSR2_AL_Msk |
			       R_IIC0_ICSR2_START_Msk | R_IIC0_ICSR2_STOP_Msk |
			       R_IIC0_ICSR2_NACKF_Msk;
	struct i2c_ra_iic_data *data = dev->data;
	iic_master_instance_ctrl_t *ctrl = &data->control_ctrl;

#ifdef CONFIG_I2C_TARGET
	if (data->target_ctrl.open) {
		i2c_ra_iic_target_eri(data);
		return;
	}
#endif /* CONFIG_I2C_TARGET */

	if (!ctrl->restarted && ((ctrl->p_reg->ICSR2 & events) == R_IIC0_ICSR2_START_Msk)) {
		ctrl->p_reg->ICSR2 = (uint8_t)~R_IIC0_ICSR2_START_Msk;
		FSP_REGISTER_READ(ctrl->p_reg->ICSR2);
		R_BSP_IrqStatusClear(R_FSP_CurrentIrqGet());
		return;
	}

	iic_master_eri_isr();
}

#ifdef CONFIG_I2C_TARGET
#define TARGET_FCONFIG_DEFAULT(index)                                                              \
	.target_fconfig =                                                                          \
		{                                                                                  \
			.channel = DT_INST_PROP(index, channel),                                   \
			.addr_mode = I2C_SLAVE_ADDR_MODE_7BIT,                                     \
			.rate = DT_INST_PROP(index, clock_frequency),                              \
			.rxi_irq = DT_INST_IRQ_BY_NAME(index, rxi, irq),                           \
			.txi_irq = DT_INST_IRQ_BY_NAME(index, txi, irq),                           \
			.tei_irq = DT_INST_IRQ_BY_NAME(index, tei, irq),                           \
			.eri_irq = DT_INST_IRQ_BY_NAME(index, eri, irq),                           \
			.eri_ipl = DT_INST_IRQ_BY_NAME(index, eri, priority),                      \
			.ipl = DT_INST_IRQ_BY_NAME(index, rxi, priority),                          \
			.p_callback = i2c_ra_iic_target_callback,                                  \
			.p_context = (void *)DEVICE_DT_INST_GET(index),                            \
			.clock_stretching_enable = true,                                           \
			.general_call_enable = false,                                              \
	},                                                                                         \
	.iic_target_ext_cfg = {                                                                    \
		.clock_settings =                                                                  \
			{                                                                          \
				.cks_value = 0,                                                    \
				.digital_filter_stages =                                           \
					DT_INST_PROP(index, target_digital_noise_filter),          \
			},                                                                         \
	},

#else /* !CONFIG_I2C_TARGET */
#define TARGET_FCONFIG_DEFAULT(index)
#endif /* CONFIG_I2C_TARGET */

#define EVENT_IIC_RXI(channel) BSP_PRV_IELS_ENUM(CONCAT(EVENT_IIC, channel, _RXI))
#define EVENT_IIC_TXI(channel) BSP_PRV_IELS_ENUM(CONCAT(EVENT_IIC, channel, _TXI))
#define EVENT_IIC_TEI(channel) BSP_PRV_IELS_ENUM(CONCAT(EVENT_IIC, channel, _TEI))
#define EVENT_IIC_ERI(channel) BSP_PRV_IELS_ENUM(CONCAT(EVENT_IIC, channel, _ERI))

#define IIC_RENESAS_RA_IRQ_INIT(index)                                                             \
	{                                                                                          \
		R_ICU->IELSR[DT_INST_IRQ_BY_NAME(index, rxi, irq)] =                               \
			EVENT_IIC_RXI(DT_INST_PROP(index, channel));                               \
		R_ICU->IELSR[DT_INST_IRQ_BY_NAME(index, txi, irq)] =                               \
			EVENT_IIC_TXI(DT_INST_PROP(index, channel));                               \
		R_ICU->IELSR[DT_INST_IRQ_BY_NAME(index, tei, irq)] =                               \
			EVENT_IIC_TEI(DT_INST_PROP(index, channel));                               \
		R_ICU->IELSR[DT_INST_IRQ_BY_NAME(index, eri, irq)] =                               \
			EVENT_IIC_ERI(DT_INST_PROP(index, channel));                               \
                                                                                                   \
		BSP_ASSIGN_EVENT_TO_CURRENT_CORE(EVENT_IIC_RXI(DT_INST_PROP(index, channel)));     \
		BSP_ASSIGN_EVENT_TO_CURRENT_CORE(EVENT_IIC_TXI(DT_INST_PROP(index, channel)));     \
		BSP_ASSIGN_EVENT_TO_CURRENT_CORE(EVENT_IIC_TEI(DT_INST_PROP(index, channel)));     \
		BSP_ASSIGN_EVENT_TO_CURRENT_CORE(EVENT_IIC_ERI(DT_INST_PROP(index, channel)));     \
                                                                                                   \
		IRQ_CONNECT(DT_INST_IRQ_BY_NAME(index, rxi, irq),                                  \
			    DT_INST_IRQ_BY_NAME(index, rxi, priority), iic_rxi_isr,                \
			    DEVICE_DT_INST_GET(index), 0);                                         \
		IRQ_CONNECT(DT_INST_IRQ_BY_NAME(index, txi, irq),                                  \
			    DT_INST_IRQ_BY_NAME(index, txi, priority), iic_txi_isr,                \
			    DEVICE_DT_INST_GET(index), 0);                                         \
		IRQ_CONNECT(DT_INST_IRQ_BY_NAME(index, tei, irq),                                  \
			    DT_INST_IRQ_BY_NAME(index, tei, priority), iic_tei_isr,                \
			    DEVICE_DT_INST_GET(index), 0);                                         \
		IRQ_CONNECT(DT_INST_IRQ_BY_NAME(index, eri, irq),                                  \
			    DT_INST_IRQ_BY_NAME(index, eri, priority), iic_eri_isr,                \
			    DEVICE_DT_INST_GET(index), 0);                                         \
                                                                                                   \
		irq_enable(DT_INST_IRQ_BY_NAME(index, rxi, irq));                                  \
		irq_enable(DT_INST_IRQ_BY_NAME(index, txi, irq));                                  \
		irq_enable(DT_INST_IRQ_BY_NAME(index, tei, irq));                                  \
		irq_enable(DT_INST_IRQ_BY_NAME(index, eri, irq));                                  \
	}

#define I2C_RA_IIC_INIT(index)                                                                     \
                                                                                                   \
	PINCTRL_DT_INST_DEFINE(index);                                                             \
                                                                                                   \
	BUILD_ASSERT(DT_INST_PROP(index, clock_frequency) <=                                       \
			     DT_INST_PROP(index, max_bitrate_supported),                           \
		     "The desire clock-frequency in devicetree exceeds max-bitrate-supported");    \
                                                                                                   \
	static const struct i2c_ra_iic_config i2c_ra_iic_config_##index = {                        \
		.pcfg = PINCTRL_DT_INST_DEV_CONFIG_GET(index),                                     \
		.clock_dev = DEVICE_DT_GET(DT_INST_CLOCKS_CTLR(index)),                            \
		.clock_subsys =                                                                    \
			{                                                                          \
				.mstp = (uint32_t)DT_INST_CLOCKS_CELL_BY_IDX(index, 0, mstp),      \
				.stop_bit = DT_INST_CLOCKS_CELL_BY_IDX(index, 0, stop_bit),        \
			},                                                                         \
		.ctrl_noise_filter_stage = 1, /* Cannot be configured. */                          \
		.ctrl_rise_time_ns = DT_INST_PROP(index, rise_time_ns),                            \
		.ctrl_fall_time_ns = DT_INST_PROP(index, fall_time_ns),                            \
		.ctrl_duty_cycle_percent = DT_INST_PROP(index, duty_cycle_percent),                \
		.max_bitrate_supported = DT_INST_PROP(index, max_bitrate_supported),               \
		.transfer_timeout = I2C_DT_INST_TRANSFER_TIMEOUT(index),                           \
		IF_ENABLED(CONFIG_I2C_RENESAS_RA_IIC_BUS_RECOVERY,                                 \
		(                                                                                  \
			.scl = GPIO_DT_SPEC_INST_GET_OR(index, scl_gpios, { 0 }),                  \
			.sda = GPIO_DT_SPEC_INST_GET_OR(index, sda_gpios, { 0 }),                  \
		))                                                                                 \
	};                                                                                         \
                                                                                                   \
	static struct i2c_ra_iic_data i2c_ra_iic_data_##index = {                                  \
		.ctrl_fconfig =                                                                    \
			{                                                                          \
				.channel = DT_INST_PROP(index, channel),                           \
				.slave = 0,                                                        \
				.rate = DT_INST_PROP(index, clock_frequency),                      \
				.addr_mode = I2C_MASTER_ADDR_MODE_7BIT,                            \
				.rxi_irq = DT_INST_IRQ_BY_NAME(index, rxi, irq),                   \
				.txi_irq = DT_INST_IRQ_BY_NAME(index, txi, irq),                   \
				.tei_irq = DT_INST_IRQ_BY_NAME(index, tei, irq),                   \
				.eri_irq = DT_INST_IRQ_BY_NAME(index, eri, irq),                   \
				.ipl = DT_INST_IRQ_BY_NAME(index, eri, priority),                  \
				.p_callback = i2c_ra_iic_ctrl_callback,                            \
				.p_context = (void *)DEVICE_DT_GET(DT_DRV_INST(index)),            \
			},                                                                         \
		TARGET_FCONFIG_DEFAULT(index)};                                                    \
                                                                                                   \
	static int i2c_renesas_ra_init##index(const struct device *dev)                            \
	{                                                                                          \
		IIC_RENESAS_RA_IRQ_INIT(index)                                                     \
		return i2c_ra_iic_init(dev);                                                       \
	}                                                                                          \
                                                                                                   \
	I2C_DEVICE_DT_INST_DEFINE(index, i2c_renesas_ra_init##index, NULL,                         \
				  &i2c_ra_iic_data_##index, &i2c_ra_iic_config_##index,            \
				  POST_KERNEL, CONFIG_I2C_INIT_PRIORITY, &i2c_ra_iic_driver_api);

DT_INST_FOREACH_STATUS_OKAY(I2C_RA_IIC_INIT)
